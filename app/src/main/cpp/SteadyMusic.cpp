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
    musicEvent++;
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
    muted = false;
    mutedPlayers = 0;
    fixAfterLoad = true;
    players = nullptr;
    searchWait = 0;
    streamChannels = sampleChannels = 0;
    musicEvent++;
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
            if (music) { musicOn |= 1u << a0; musicEvent++; }
            else if (musicOn >> a0 & 1) { musicOn &= ~(1u << a0); musicEvent++; }
        }
        else if (id == 0x01 && a0 < 16) // STOP_SEQ
        {
            if (musicOn >> a0 & 1) { musicOn &= ~(1u << a0); musicEvent++; }
            mutedPlayers &= ~(1u << a0);
        }
        else if (id == 0x06 && a0 < 16 && a1 == 6 && a3 == 2) // PLAYER_PARAM: the player's volume
        {
            gameVolume[a0] = (s16) a2;
            if (muted && (musicOn >> a0 & 1))
            {
                const u32 silent = (u16) -32768;
                memcpy(ram(cmd + 16), &silent, 4);
            }
        }
        // START_PREPARED_SEQ, PAUSE_SEQ on a song's player: the copy takes the game's state again
        // (a song paused for a jingle or a battle and going on again stays paused in the copy,
        // which hears none of the game's commands once started).
        else if ((id == 0x03 || id == 0x04) && a0 < 16 && song((int)a0)) musicEvent++;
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

bool SoundCommandWatcher::song(int p) const
{
    return (musicOn >> p & 1) || playerTracks(players, p) >= 4;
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
        const bool music = n >= 4;
        if (music == ((musicOn >> p & 1) != 0)) continue;
        if (music) musicOn |= 1u << p; else musicOn &= ~(1u << p);
        musicEvent++;
    }
}

bool SoundCommandWatcher::songSounding(bool& paused) const
{
    paused = false;
    if (!idsAt(players)) return true; // (players not found: nothing to wait on)
    bool sounding = false;
    for (int p = 0; p < 16; p++)
    {
        if (!(musicOn >> p & 1)) continue;
        const u8* pl = players + p * 0x24;
        if (!(pl[0] & 1) || playerTracks(players, p) < 4) continue;
        if (pl[0] & 4) paused = true;
        else sounding = true;
    }
    return sounding;
}

void SoundCommandWatcher::setMuted(bool on)
{
    if (on == muted) return;
    if (on)
    {
        if (!players || !idsAt(players)) return; // (not yet: the songs stay as they are)
        // The volume the songs have now, to give back after. (Never one of our silences: those
        // are always given back before the songs are silenced again.)
        for (int p = 0; p < 16; p++)
            if (musicOn >> p & 1)
            {
                s16 v;
                memcpy(&v, players + p * 0x24 + 6, 2);
                gameVolume[p] = v == -32768 ? 0 : v;
            }
        muted = true;
        muteStep = 0;
        mutedAt = players;
        return;
    }
    muted = false;
    // Given back where they were silenced, even if the players were lost from sight meanwhile
    // (else the game's songs stayed silent from then on).
    u8* at = idsAt(players) ? players : (idsAt(mutedAt) ? mutedAt : nullptr);
    if (at)
        for (int p = 0; p < 16; p++)
            if (mutedPlayers >> p & 1)
                memcpy(at + p * 0x24 + 6, &gameVolume[p], 2);
    mutedPlayers = 0;
    mutedAt = nullptr;
}

// (Once a frame of the game's.)
void SoundCommandWatcher::applyMute()
{
    if (!muted || !players || !idsAt(players)) return;
    mutedAt = players;
    if (muteStep < MuteSteps) muteStep++;
    for (int p = 0; p < 16; p++)
        if (musicOn >> p & 1)
        {
            // (Volumes are in tenths of a decibel.)
            const s16 quieter = muteStep >= MuteSteps ? (s16) -32768
                : (s16) std::max(-32768, gameVolume[p] - 20 * muteStep * muteStep);
            memcpy(players + p * 0x24 + 6, &quieter, 2);
            mutedPlayers |= 1u << p;
        }
}

void SoundCommandWatcher::lendVolumes(bool give)
{
    if (!muted || !idsAt(mutedAt)) return;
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

SteadyMusic::SteadyMusic() : frameBuffer(4096 * 2), ring(16384) {}

SteadyMusic::~SteadyMusic()
{
    detach();
}

void SteadyMusic::attach(NDS* n)
{
    end();
    live = n;
    // DS mode only (the copy is made as a DS)
    if (live && live->ConsoleType == 0)
        watcher.attach(live);
    else
        watcher.detach();
    event = watcher.musicEvent;
}

void SteadyMusic::detach()
{
    end();
    watcher.detach();
    live = nullptr;
    copy.reset();
}

void SteadyMusic::reset()
{
    end();
    gaveUp = false;
    sinceEvent = SettleFramesOverSong;
    watcher.resumed();
    event = watcher.musicEvent;
}

void SteadyMusic::update(bool enabled, bool fast, int audioInterpolation)
{
    if (!live || live->ConsoleType != 0)
        return;

    if (enabled && !copy)
        prepare();

    const bool wanted = enabled && (fast || playing);
    if (wanted)
        watcher.detect();

    if (wanted && watcher.musicOn && !watcher.streamChannels)
    {
        if (event != watcher.musicEvent)
        {
            event = watcher.musicEvent;
            notSoundingFrames = 0;
            sinceEvent = 0;
            end();
            gaveUp = false;
        }
        else if (sinceEvent < SettleFramesOverSong)
            sinceEvent++;

        bool paused = false;
        if (fast && !playing && !gaveUp && sinceEvent >= SettleFrames)
        {
            if (!watcher.songSounding(paused))
            {
                // Not yet: the song has been prepared but not started, or is paused. Taken
                // only once it plays in the game, else the copy waits for a start it never hears.
                if (++notSoundingFrames >= NotSoundingGiveUpFrames)
                    gaveUp = true;
            }
            else if (paused && sinceEvent < SettleFramesOverSong)
                ; // a jingle: left to the game
            else if (!begin())
                gaveUp = true;
            else
                quietChannels(watcher.sampleChannels);
        }
    }
    else
    {
        if (playing) end();
        gaveUp = false;
        sinceEvent = SettleFramesOverSong;
        event = watcher.musicEvent;
    }

    if (!playing)
    {
        watcher.setMuted(false);
        active.store(false, std::memory_order_release);
        return;
    }

    if (interpolation != audioInterpolation)
    {
        interpolation = audioInterpolation;
        copy->SPU.SetInterpolation(static_cast<AudioInterpolation>(audioInterpolation));
    }

    if (!watcher.players && findWait-- <= 0)
    {
        watcher.players = watcher.findPlayers();
        findWait = 120;
    }
    mirrorVolumes();
    watcher.setMuted(true);
    watcher.applyMute();

    // The copy runs as its sound is played, however fast the game goes: whenever less than the
    // reserve is left. After a stutter it catches up over the next few frames, and nothing of the
    // song is lost.
    for (int k = 0; k < MaxCatchUp && ring.size() < ReserveFrames; k++)
    {
        const int got = frame(frameBuffer.data(), (int) frameBuffer.size() / 2);
        if (got > 0) ring.write(frameBuffer.data(), got);
        bool heard = false;
        for (int i = 0; i < got * 2 && !heard; i++)
            heard = frameBuffer[i] > 8 || frameBuffer[i] < -8;
        silentFrames = heard ? 0 : silentFrames + 1;
    }
    // A copy that plays nothing (a song it can't follow): the game's own sound instead, until
    // the next song.
    if (silentFrames >= SilentGiveUpFrames)
    {
        end();
        gaveUp = true;
        return;
    }
    active.store(playing, std::memory_order_release);
}

// The second console, made ahead of time: making it takes long enough to be a stutter.
void SteadyMusic::prepare()
{
    if (!copy)
    {
        NDSArgs args;
        args.ARM9BIOS = std::make_unique<ARM9BIOSImage>(live->GetARM9BIOS());
        args.ARM7BIOS = std::make_unique<ARM7BIOSImage>(live->GetARM7BIOS());
        args.JIT = std::nullopt; // (its sound processor idles most of the time: the interpreter is enough)
        args.OutputSampleRate = 48000.0;
        copy = std::make_unique<NDS>(std::move(args), nullptr);
        copy->Reset();
        copy->Start();
        interpolation = -1;
    }
    if (state.empty())
        state.resize(24u << 20);
}

bool SteadyMusic::begin()
{
    playing = false;
    prepare();

    u32 length = 0;
    for (int tries = 0; !length; tries++)
    {
        Savestate save(state.data(), (u32) state.size(), true);
        if (live->DoSavestate(&save) && !save.Error)
        {
            save.Finish();
            length = save.Length();
        }
        else if (tries)
            return false;
        else
            state.resize(state.size() * 2);
    }

    NDS& n = *copy;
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
    for (u32& c : cnt) c = 0;
    silentFrames = 0;
    start.store(ring.written(), std::memory_order_release);
    playing = true;
    return true;
}

int SteadyMusic::frame(s16* out, int maxFrames)
{
    NDS& n = *copy;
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

// The game's volume for each song's player given to the copy's (the game fades songs from its
// main processor, which the copy has not got). The copy's effect players are kept silent: it took
// any that were sounding as it started, and the commands that stop them never reach it.
void SteadyMusic::mirrorVolumes()
{
    const u8* livePlayers = SoundCommandWatcher::idsAt(watcher.players) ? watcher.players : nullptr;
    if (!playing || !copy || !livePlayers) return;
    NDS& n = *copy;
    const struct { const u8* from; u8* to; size_t size; } where[] = {
        { live->ARM7WRAM, n.ARM7WRAM, live->ARM7WRAMSize }, { live->SharedWRAM, n.SharedWRAM, live->SharedWRAMSize },
        { live->MainRAM, n.MainRAM, (size_t) live->MainRAMMask + 1 } };
    for (const auto& w : where)
    {
        if (!w.from || !w.to || livePlayers < w.from || livePlayers + 16 * 0x24 > w.from + w.size) continue;
        u8* mine = w.to + (livePlayers - w.from);
        const s16 silent = -32768;
        for (int p = 0; p < 16; p++)
        {
            if (watcher.musicOn >> p & 1)
                // (The player's own volume byte too: a song brought in slowly by the game
                // otherwise stayed at its starting volume in the copy.)
                mine[p * 0x24 + 5] = livePlayers[p * 0x24 + 5];
            if (watcher.mutedPlayers >> p & 1)
                memcpy(mine + p * 0x24 + 6, &watcher.gameVolume[p], 2);
            else if (watcher.musicOn >> p & 1)
                memcpy(mine + p * 0x24 + 6, livePlayers + p * 0x24 + 6, 2);
            else if (SoundCommandWatcher::playerTracks(mine, p) < 4)
                memcpy(mine + p * 0x24 + 6, &silent, 2);
        }
        return;
    }
}

// The hardware channels the game has locked for sounds it plays itself (a cry) stopped in the
// copy: the game stops them itself, and the copy would play on what they hold.
void SteadyMusic::quietChannels(u32 channels)
{
    if (!playing || !copy) return;
    for (int ch = 0; ch < 16; ch++)
        if (channels >> ch & 1)
        {
            const u32 at = 0x04000400 + ch * 16;
            copy->ARM7Write32(at, copy->ARM7Read32(at) & ~(1u << 31));
        }
}

void SteadyMusic::end()
{
    watcher.setMuted(false);
    playing = false;
    active.store(false, std::memory_order_release);
}

}
