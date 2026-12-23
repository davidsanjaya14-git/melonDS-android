#include "SteadyMusic.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include "Args.h"
#include "Savestate.h"
#include "SPU.h"

using namespace melonDS;

namespace MelonDSAndroid
{

// ---------------------------------------------------------------------------------------------
// SoundCommandWatcher
// Layouts: NitroSDK (pret/pokediamond SND_command_shared.h, SND_seq_shared.h). A sound player
// (SNDPlayer) is 0x24 bytes: flags at +0 (bit 0 active, bit 2 paused), its id at +1, prio +4,
// volume +5, extFader +6, track numbers +8 (16 bytes, 0xFF where none).
// ---------------------------------------------------------------------------------------------

void SoundCommandWatcher::attach(NDS* n)
{
    nds = n;
    musicOn = 0;
    mutedPlayers = 0;
    streamChannels = sampleChannels = 0;
    players = nullptr;
    searchWait = 0;
    std::fill(seen, seen + 16, false);
    if (nds)
    {
        nds->IPCSendUser = this;
        nds->IPCSendHook = &SoundCommandWatcher::onSend;
    }
}

void SoundCommandWatcher::detach()
{
    if (nds && nds->IPCSendUser == this)
    {
        nds->IPCSendHook = nullptr;
        nds->IPCSendUser = nullptr;
    }
    nds = nullptr;
    players = nullptr;
}

void SoundCommandWatcher::resumed()
{
    std::fill(seen, seen + 16, false);
    // (A state saved while the songs were silenced has them silent: given back their volume
    // once the players are found again.)
    mutedPlayers = 0;
    fixAfterLoad = true;
    players = nullptr;
    searchWait = 0;
    streamChannels = sampleChannels = 0;
    for (int p = 0; p < 16; p++)
    {
        songId[p]++;
        started[p] = true;
        age[p] = 1000;
    }
}

u8* SoundCommandWatcher::ram(u32 addr)
{
    return nds->MainRAM + (addr & nds->MainRAMMask);
}

u32 SoundCommandWatcher::read32(u32 addr)
{
    u32 v;
    memcpy(&v, ram(addr), 4);
    return v;
}

static bool inMain(u32 addr)
{
    return addr >= 0x02000000 && addr < 0x03000000;
}

// How many tracks a sequence opens: its first command, 0xFE, and a mask of the tracks.
int SoundCommandWatcher::tracks(u32 base, u32 offset)
{
    const u32 at = base + offset;
    if (!inMain(at)) return 0;
    const u8* p = ram(at);
    if (p[0] != 0xFE) return 1;
    unsigned mask = p[1] | p[2] << 8;
    int n = 0;
    for (; mask; mask &= mask - 1) n++;
    return n;
}

void SoundCommandWatcher::onSend(void* user, u32 word)
{
    auto* self = static_cast<SoundCommandWatcher*>(user);
    if ((word & 0x1F) == 7) self->commands(word >> 6);
}

void SoundCommandWatcher::commands(u32 cmd)
{
    for (int guard = 0; nds && inMain(cmd) && guard < 256; guard++)
    {
        const u32 id = read32(cmd + 4);
        const u32 a0 = read32(cmd + 8), a1 = read32(cmd + 12), a2 = read32(cmd + 16), a3 = read32(cmd + 20);
        if ((id == 0x00 || id == 0x02) && a0 < 16) // START_SEQ, PREPARE_SEQ
        {
            const bool music = tracks(a1, a2) >= 4; // songs open 4 or more tracks, effects and cries fewer
            seen[a0] = true;
            gameVolume[a0] = 0; // (the sound processor starts a player at full: PlayerInit)
            mutedPlayers &= ~(1u << a0);
            songId[a0]++;
            started[a0] = id == 0x00;
            stopped[a0] = false;
            age[a0] = 0;
            if (music) musicOn |= 1u << a0; else musicOn &= ~(1u << a0);
        }
        else if (id == 0x01 && a0 < 16) // STOP_SEQ
        {
            stopped[a0] = true;
            musicOn &= ~(1u << a0);
            mutedPlayers &= ~(1u << a0);
        }
        else if (id == 0x03 && a0 < 16) // START_PREPARED_SEQ
        {
            started[a0] = true;
            age[a0] = 0;
        }
        else if (id == 0x06 && a0 < 16 && a1 == 6 && a3 == 2) // PLAYER_PARAM: the player's volume
        {
            gameVolume[a0] = (s16) a2;
            if (mutedPlayers >> a0 & 1)
            {
                const u32 silent = (u16) -32768;
                memcpy(ram(cmd + 16), &silent, 4);
            }
        }
        // TRACK_PARAM, MUTE_TRACK, ALLOCATABLE_CHANNEL, PLAYER_LOCAL_VAR
        else if (id >= 0x07 && id <= 0x0A && (a0 & 0xFFFFFF) < 16) trackCommands[a0 & 0xFFFFFF]++;
        else if (id == 26) // LOCK_CHANNEL: 2 or more at once is streamed music, one a sample
            (__builtin_popcount(a0 & 0xFFFF) >= 2 ? streamChannels : sampleChannels) |= a0 & 0xFFFF;
        else if (id == 27) // UNLOCK_CHANNEL
        {
            streamChannels &= ~a0;
            sampleChannels &= ~a0;
        }
        cmd = read32(cmd);
    }
}

bool SoundCommandWatcher::playersAt(const u8* m)
{
    for (int p = 0; p < 16; p++)
        if (m[p * 0x24 + 1] != p || m[p * 0x24] > 7) return false;
    return true;
}

bool SoundCommandWatcher::idsAt(const u8* m)
{
    if (!m) return false;
    for (int p = 0; p < 16; p++)
        if (m[p * 0x24 + 1] != p) return false;
    return true;
}

int SoundCommandWatcher::playerTracks(const u8* pl, int p)
{
    if (!pl || !idsAt(pl)) return 0;
    const u8* m = pl + p * 0x24;
    if (!(m[0] & 1)) return 0;
    int n = 0;
    for (int t = 0; t < 16; t++) n += m[8 + t] != 0xFF;
    return n;
}

u8* SoundCommandWatcher::findPlayers()
{
    if (!nds) return nullptr;
    const struct { u8* mem; u32 size; } where[] = {
        { nds->ARM7WRAM, nds->ARM7WRAMSize }, { nds->SharedWRAM, nds->SharedWRAMSize }, { nds->MainRAM, nds->MainRAMMask + 1 } };
    for (const auto& w : where)
    {
        if (!w.mem || w.size < 16 * 0x24) continue;
        for (u32 o = 0; o + 16 * 0x24 <= w.size; o += 4)
            if (playersAt(w.mem + o)) return w.mem + o;
    }
    return nullptr;
}

void SoundCommandWatcher::detect()
{
    if (!nds) return;
    for (int& a : age) if (a < 1000) a++;
    if (players && !idsAt(players)) players = nullptr;
    if (!players)
    {
        if (searchWait) { searchWait--; return; }
        players = findPlayers();
        if (!players) { searchWait = 120; return; }
    }
    if (fixAfterLoad)
    {
        fixAfterLoad = false;
        for (int p = 0; p < 16; p++)
        {
            u8* pl = players + p * 0x24;
            s16 v;
            memcpy(&v, pl + 6, 2);
            if ((pl[0] & 1) && playerTracks(players, p) >= 4 && v == -32768)
            {
                const s16 full = 0;
                memcpy(pl + 6, &full, 2);
            }
        }
    }
    for (int p = 0; p < 16; p++)
    {
        const u8* pl = players + p * 0x24;
        if (!(pl[0] & 1) || seen[p]) continue;
        int n = 0;
        for (int t = 0; t < 16; t++) n += pl[8 + t] != 0xFF;
        seen[p] = true;
        started[p] = true;
        stopped[p] = false;
        age[p] = 1000;
        if (n >= 4) musicOn |= 1u << p; else musicOn &= ~(1u << p);
    }
}

SoundCommandWatcher::Song SoundCommandWatcher::status(int p) const
{
    if (!(musicOn >> p & 1) || !idsAt(players)) return Song::None;
    const u8* pl = players + p * 0x24;
    // (The sound processor gets to a command a little after it is sent.)
    if (!(pl[0] & 1)) return age[p] < 30 ? Song::Waiting : Song::None;
    if (!started[p]) return Song::Waiting;
    return (pl[0] & 4) ? Song::Paused : Song::Sounding;
}

void SoundCommandWatcher::mute(u32 wanted, u32 atOnce)
{
    // Given back where they were silenced, even if the players were lost from sight meanwhile
    // (else the game's songs stayed silent from then on).
    u8* at = idsAt(players) ? players : (idsAt(mutedAt) ? mutedAt : nullptr);
    if (!at) return;
    mutedAt = at;
    for (int p = 0; p < 16; p++)
    {
        u8* volume = at + p * 0x24 + 6;
        const u32 bit = 1u << p;
        if (wanted & bit)
        {
            if (!(mutedPlayers & bit))
            {
                // The volume it has now, to give back after (one just started may not have got to
                // what the game asked for yet)
                s16 v;
                memcpy(&v, volume, 2);
                if (age[p] > 3) gameVolume[p] = v == -32768 ? 0 : v;
                mutedPlayers |= bit;
                muteStep[p] = atOnce & bit ? MuteSteps : 0;
            }
            if (muteStep[p] < MuteSteps) muteStep[p]++;
            // (Volumes are in tenths of a decibel.)
            const s16 quieter = muteStep[p] >= MuteSteps ? (s16) -32768
                : (s16) std::max(-32768, gameVolume[p] - 20 * muteStep[p] * muteStep[p]);
            memcpy(volume, &quieter, 2);
        }
        else if (mutedPlayers & bit)
        {
            memcpy(volume, &gameVolume[p], 2);
            mutedPlayers &= ~bit;
        }
    }
}

void SoundCommandWatcher::lendVolumes(bool give)
{
    if (!mutedPlayers || !idsAt(mutedAt)) return;
    for (int p = 0; p < 16; p++)
        if (mutedPlayers >> p & 1)
        {
            s16 v;
            if (give) memcpy(&lent[p], mutedAt + p * 0x24 + 6, 2);
            v = give ? gameVolume[p] : lent[p];
            memcpy(mutedAt + p * 0x24 + 6, &v, 2);
        }
}

// ---------------------------------------------------------------------------------------------
// StereoRing
// ---------------------------------------------------------------------------------------------

StereoRing::StereoRing(int capacityFrames) : buffer((size_t) capacityFrames * 2), capacity(capacityFrames) {}

int StereoRing::size() const
{
    return (int) (writePos.load(std::memory_order_acquire) - readPos.load(std::memory_order_acquire));
}

int StereoRing::write(const s16* data, int frames)
{
    const u64 w = writePos.load(std::memory_order_relaxed);
    const u64 r = readPos.load(std::memory_order_acquire);
    const int room = capacity - (int) (w - r);
    const int n = std::min(frames, room);
    for (int i = 0; i < n; i++)
    {
        const size_t at = (size_t) ((w + i) % capacity) * 2;
        buffer[at] = data[i * 2];
        buffer[at + 1] = data[i * 2 + 1];
    }
    writePos.store(w + n, std::memory_order_release);
    return n;
}

int StereoRing::read(s16* data, int frames)
{
    const u64 r = readPos.load(std::memory_order_relaxed);
    const u64 w = writePos.load(std::memory_order_acquire);
    const int n = std::min(frames, (int) (w - r));
    for (int i = 0; i < n; i++)
    {
        const size_t at = (size_t) ((r + i) % capacity) * 2;
        data[i * 2] = buffer[at];
        data[i * 2 + 1] = buffer[at + 1];
    }
    readPos.store(r + n, std::memory_order_release);
    return n;
}

void StereoRing::dropTo(u64 pos)
{
    const u64 r = readPos.load(std::memory_order_relaxed);
    const u64 w = writePos.load(std::memory_order_acquire);
    if (pos > r) readPos.store(std::min(pos, w), std::memory_order_release);
}

void StereoRing::drop(int frames)
{
    const u64 r = readPos.load(std::memory_order_relaxed);
    const u64 w = writePos.load(std::memory_order_acquire);
    const int n = std::min(frames, (int) (w - r));
    readPos.store(r + n, std::memory_order_release);
}

// ---------------------------------------------------------------------------------------------
// SteadyMusic
// ---------------------------------------------------------------------------------------------

SteadyMusic::SteadyMusic() : frameBuffer(4096 * 2)
{
    std::fill(gaveUp, gaveUp + 16, ~0u);
}

SteadyMusic::~SteadyMusic()
{
    detach();
}

void SteadyMusic::attach(NDS* n)
{
    stopAll();
    live = n;
    // DS mode only (the copy is made as a DS)
    if (live && live->ConsoleType == 0)
        watcher.attach(live);
    else
        watcher.detach();
}

void SteadyMusic::detach()
{
    stopAll();
    watcher.detach();
    live = nullptr;
    for (Voice& v : voices) v.copy.reset();
}

void SteadyMusic::reset()
{
    stopAll();
    watcher.resumed();
}

SoundCommandWatcher::Song SteadyMusic::inGame(const Voice& v) const
{
    return watcher.songId[v.player] == v.songId ? watcher.status(v.player) : SoundCommandWatcher::Song::None;
}

void SteadyMusic::stop(Voice*& v)
{
    if (!v) return;
    v->mode.store(Mode::Off, std::memory_order_release);
    v->player = -1;
    v = nullptr;
}

void SteadyMusic::stopAll()
{
    stop(jingle);
    stop(song);
    if (live) watcher.mute(0, 0);
}

void SteadyMusic::update(bool enabled, bool fast, int audioInterpolation)
{
    typedef SoundCommandWatcher::Song Song;
    if (!live || live->ConsoleType != 0)
        return;

    if (enabled)
        for (Voice& v : voices)
            if (!v.copy)
            {
                prepare(v);
                break; // (one a frame)
            }

    const bool wanted = enabled && (fast || song || jingle);
    if (wanted)
        watcher.detect();
    if (!wanted || watcher.streamChannels || !watcher.players)
    {
        stopAll();
        for (int p = 0; p < 16; p++) gaveUp[p] = watcher.songId[p] - 1;
        return;
    }

    // The game's own songs decide: the one followed plays until it stops itself. Another sequence
    // started over it is an effect, however many tracks it has, and is left to the game.
    if (song)
    {
        const Song s = inGame(*song);
        if (s == Song::Sounding)
            song->gameFrames++;
        if (s == Song::None)
        {
            Voice* over = song;
            song = nullptr;
            if (jingle && !jingle->lastFrame && inGame(*jingle) != Song::None)
                std::swap(song, jingle);
            // (A short one that came to its end by itself is a jingle, with nothing under it.)
            if (!jingle && !song && fast && watcher.endedItself(over->player) && over->gameFrames <= JingleFrames)
            {
                over->lastFrame = over->gameFrames + ReleaseFrames;
                jingle = over;
            }
            else
                stop(over);
        }
    }
    if (jingle && !jingle->lastFrame)
    {
        const Song s = inGame(*jingle);
        if (s == Song::Sounding)
            jingle->gameFrames++;
        if (s != Song::None && song && inGame(*song) == Song::Sounding)
            stop(jingle); // (the song goes on under it after all)
        else if (s == Song::None)
        {
            // Over in the game, which runs faster: played to its end at its own speed
            if (jingle->gameFrames <= JingleFrames)
                jingle->lastFrame = jingle->gameFrames + ReleaseFrames;
            else
                stop(jingle);
        }
    }
    if (jingle && jingle->lastFrame && jingle->copyFrames >= jingle->lastFrame && jingle->ring.size() < 960)
        stop(jingle);

    // A new song: taken at once, from its first note.
    if (fast && (!song || inGame(*song) == Song::Paused) && (!jingle || jingle->lastFrame))
    {
        int newest = -1;
        for (int p = 0; p < 16; p++)
            if (watcher.status(p) == Song::Sounding && watcher.songId[p] != gaveUp[p]
                && !(song && song->player == p)
                && (newest < 0 || watcher.age[p] < watcher.age[newest]))
                newest = p;
        if (newest >= 0)
        {
            Voice& v = (song ? song : jingle) == &voices[0] ? voices[1] : voices[0];
            stop(jingle);
            if (begin(v, newest))
                (song ? jingle : song) = &v;
            else
                gaveUp[newest] = watcher.songId[newest];
        }
    }

    u32 silenced = 0, atOnce = 0;
    for (Voice* v : { song, jingle })
        if (v && !v->lastFrame)
        {
            silenced |= 1u << v->player;
            if (v->fromStart.load(std::memory_order_relaxed)) atOnce |= 1u << v->player;
        }

    for (Voice* v : { song, jingle })
        if (v)
        {
            const bool play = v->lastFrame || (inGame(*v) == Song::Sounding && !(v == song && jingle));
            v->mode.store(play ? Mode::Play : Mode::Hold, std::memory_order_release);
            if (play) run(*v, audioInterpolation);
        }
    watcher.mute(silenced, atOnce);

    // A copy that plays nothing (a song it can't follow): the game's own sound instead, until
    // the next song.
    for (Voice** v : { &song, &jingle })
        if (*v && (*v)->silentFrames >= ((*v)->fromStart.load(std::memory_order_relaxed) ? SilentStartGiveUpFrames : SilentGiveUpFrames))
        {
            gaveUp[(*v)->player] = (*v)->songId;
            stop(*v);
        }
}

// A second console, made ahead of time: making it takes long enough to be a stutter.
void SteadyMusic::prepare(Voice& v)
{
    if (!v.copy)
    {
        NDSArgs args;
        args.ARM9BIOS = std::make_unique<ARM9BIOSImage>(live->GetARM9BIOS());
        args.ARM7BIOS = std::make_unique<ARM7BIOSImage>(live->GetARM7BIOS());
        args.JIT = std::nullopt; // (its sound processor idles most of the time: the interpreter is enough)
        args.OutputSampleRate = 48000.0;
        v.copy = std::make_unique<NDS>(std::move(args), nullptr);
        v.copy->Reset();
        v.copy->Start();
        v.interpolation = -1;
    }
    if (state.empty())
        state.resize(24u << 20);
}

bool SteadyMusic::begin(Voice& v, int player)
{
    prepare(v);
    v.player = player;
    v.songId = watcher.songId[player];
    v.updates = v.gameFrames = v.copyFrames = v.lastFrame = v.silentFrames = 0;
    v.fromStart.store(watcher.age[player] <= YoungFrames, std::memory_order_release);
    if (!take(v))
    {
        v.player = -1;
        return false;
    }
    v.start.store(v.ring.written(), std::memory_order_release);
    return true;
}

// The game as it is now, into the copy.
bool SteadyMusic::take(Voice& v)
{
    v.trackCommands = watcher.trackCommands[v.player];
    u32 length = 0;
    // (The songs with their own volumes: the copy is to be heard.)
    watcher.lendVolumes(true);
    for (int tries = 0; !length && tries < 2; tries++)
    {
        if (tries) state.resize(state.size() * 2);
        Savestate save(state.data(), (u32) state.size(), true);
        if (live->DoSavestate(&save) && !save.Error)
        {
            save.Finish();
            length = save.Length();
        }
    }
    watcher.lendVolumes(false);
    if (!length)
        return false;

    NDS& n = *v.copy;
    // (Which processor has the shared work memory, WRAMCNT: set as the game has it first, through
    // the register, so loading the state really changes the mapping.)
    const u8 wramCnt = live->ARM9Read8(0x04000247);
    n.ARM9Write8(0x04000247, wramCnt ^ 3);
    n.ARM9Write8(0x04000247, wramCnt);
    Savestate load(state.data(), length, false);
    const bool loaded = !load.Error && n.DoSavestate(&load) && !load.Error;
    if (!loaded)
        return false;
    n.ARM9Write8(0x04000247, wramCnt ^ 3);
    n.ARM9Write8(0x04000247, wramCnt);

    // (A state from the JIT has no instructions waiting in the sound processor's pipeline,
    // which the interpreter runs from: read again from where it is.)
    n.ARM7.FillPipeline();
    // The main processor stopped for good: halted, with no interrupt that could wake it.
    n.IME[0] = 0;
    n.IE[0] = 0;
    n.ARM9.Halt(1);
    // Nothing of it is drawn: both 2D engines and the 3D engine powered off.
    n.ARM9Write16(0x04000304, 0);
    // (What the sound chip had mixed but not handed out belongs to the game's own sound.)
    while (n.SPU.GetOutputSize() > 0 && n.SPU.ReadOutput(frameBuffer.data(), 1024) > 0) {}
    // The hardware channels the game has locked for sounds it plays itself (a cry) stopped in the
    // copy: the game stops them itself, and the copy would play on what they hold.
    for (int ch = 0; ch < 16; ch++)
        if (watcher.sampleChannels >> ch & 1)
        {
            const u32 at = 0x04000400 + ch * 16;
            n.ARM7Write32(at, n.ARM7Read32(at) & ~(1u << 31));
        }
    return true;
}

// After one of the game's frames, for a song being heard.
void SteadyMusic::run(Voice& v, int audioInterpolation)
{
    if (v.interpolation != audioInterpolation)
    {
        v.interpolation = audioInterpolation;
        v.copy->SPU.SetInterpolation(static_cast<AudioInterpolation>(audioInterpolation));
    }

    // The game goes on setting up a song's tracks just after starting it, with commands the copy
    // never hears: taken again after them, before any of it is made into sound.
    v.updates++;
    if (v.fromStart.load(std::memory_order_relaxed) && v.updates <= StartWait && !v.lastFrame)
    {
        if (v.trackCommands != watcher.trackCommands[v.player]) take(v);
        if (v.updates < StartWait) return;
    }
    if (!v.lastFrame) mirrorVolumes(v);
    else if (const u8* mine = copyPlayers(v); mine && !(mine[v.player * 0x24] & 1))
        v.lastFrame = std::min(v.lastFrame, v.copyFrames + ReleaseFrames);

    // The copy runs as its sound is played, however fast the game goes: whenever less than the
    // reserve is left. After a stutter it catches up over the next few frames, and nothing of the
    // song is lost.
    for (int k = 0; k < MaxCatchUp && v.ring.size() < ReserveFrames && (!v.lastFrame || v.copyFrames < v.lastFrame); k++)
    {
        const int got = frame(v, frameBuffer.data(), (int) frameBuffer.size() / 2);
        v.copyFrames++;
        if (got > 0) v.ring.write(frameBuffer.data(), got);
        bool heard = false;
        for (int i = 0; i < got * 2 && !heard; i++)
            heard = frameBuffer[i] > 8 || frameBuffer[i] < -8;
        // (Nor is it given up while the game itself keeps it silent.)
        v.silentFrames = heard || watcher.gameVolume[v.player] < -500 ? 0 : v.silentFrames + 1;
    }
}

int SteadyMusic::frame(Voice& v, s16* out, int maxFrames)
{
    NDS& n = *v.copy;
    // What the sound processor sends the main one, read off as the main processor would (a full
    // FIFO stalls the driver).
    for (int i = 0; i < 16 && !(n.ARM9Read16(0x04000184) & 0x100); i++) n.ARM9Read32(0x04100000);
    // The flag in the shared work area the main processor releases (else the driver waits on it).
    const u32 flagAt = n.MainRAMMask + 1 > 0x400000 ? 0x02FFFF96 : 0x027FFF96;
    const u16 flag = n.ARM7Read16(flagAt);
    if (flag & 1) n.ARM7Write16(flagAt, flag & ~1);
    n.RunFrame();
    int got = 0;
    const int avail = n.SPU.GetOutputSize();
    if (avail > 0) got = n.SPU.ReadOutput(out, std::min(avail, maxFrames));
    return got;
}

// The driver's players in the copy's memory
u8* SteadyMusic::copyPlayers(Voice& v)
{
    const u8* at = SoundCommandWatcher::idsAt(watcher.players) ? watcher.players : nullptr;
    if (!v.copy || !at) return nullptr;
    NDS& n = *v.copy;
    const struct { const u8* from; u8* to; size_t size; } where[] = {
        { live->ARM7WRAM, n.ARM7WRAM, live->ARM7WRAMSize }, { live->SharedWRAM, n.SharedWRAM, live->SharedWRAMSize },
        { live->MainRAM, n.MainRAM, (size_t) live->MainRAMMask + 1 } };
    for (const auto& w : where)
        if (w.from && w.to && at >= w.from && at + 16 * 0x24 <= w.from + w.size)
        {
            u8* mine = w.to + (at - w.from);
            return SoundCommandWatcher::idsAt(mine) ? mine : nullptr;
        }
    return nullptr;
}

// The game's volume for the song's player given to the copy's (the game fades songs from its
// main processor, which the copy has not got). The copy's other players are kept silent: it took
// any that were sounding as it started, and the commands that stop them never reach it.
void SteadyMusic::mirrorVolumes(Voice& v)
{
    u8* mine = copyPlayers(v);
    if (!mine) return;
    const u8* theirs = watcher.players;
    const s16 silent = -32768;
    for (int p = 0; p < 16; p++)
    {
        u8* volume = mine + p * 0x24 + 6;
        if (p != v.player)
        {
            memcpy(volume, &silent, 2);
            continue;
        }
        // (The player's own volume byte too: a song brought in slowly by the game
        // otherwise stayed at its starting volume in the copy.)
        mine[p * 0x24 + 5] = theirs[p * 0x24 + 5];
        if (watcher.mutedPlayers >> p & 1)
            memcpy(volume, &watcher.gameVolume[p], 2);
        else
            memcpy(volume, theirs + p * 0x24 + 6, 2);
    }
}

}
