#ifndef MELONDS_STEADYMUSIC_H
#define MELONDS_STEADYMUSIC_H

// Fast forward's music at normal speed and pitch ("steady").
//
// A DS game's music is played by its sound processor (ARM7, Nintendo's sound driver) from data
// the main processor has already put in memory; the main processor only sends it commands. So a
// second console given the game's state, with its main processor halted for good, goes on
// playing exactly the song the game was playing, by itself. While fast forward runs, that copy
// is run at normal speed and its sound is played instead of the sped-up game's. A new song in
// the game (seen in the sound commands the game sends) makes a new copy.
//
// Adapted from NoSplitNX (frontend/ff_music.h, frontend/game_music.h), itself adapted from
// PokeDaisy's pk_nds_music. GNU GPL version 3.

#include <atomic>
#include <memory>
#include <vector>
#include "NDS.h"

namespace MelonDSAndroid
{

// The game's sound commands, read as they are sent (NitroSDK SND_FlushCommand, IPC tag 7):
// which of the 16 sequence players play a song, and when one starts, stops or is paused.
class SoundCommandWatcher
{
public:
    void attach(melonDS::NDS* nds);
    void detach();
    // After a state is loaded or the console reset: the songs playing are found again.
    void resumed();
    // Every frame: songs already playing that no command was seen for (a loaded state).
    void detect();

    static bool playersAt(const melonDS::u8* m);
    // Looser check of players already found: only their ids (their flags can hold more bits
    // than at rest, as during a battle).
    static bool idsAt(const melonDS::u8* m);
    static int playerTracks(const melonDS::u8* players, int p);
    melonDS::u8* findPlayers();

    // The players a song was started on (by its tracks: some long effects count as songs too)
    melonDS::u32 musicOn = 0;
    melonDS::u32 streamChannels = 0, sampleChannels = 0;
    melonDS::u8* players = nullptr;

    // What a player's song is doing in the game now
    enum class Song { None, Waiting, Paused, Sounding };
    Song status(int p) const;
    // Whether the last one came to its end, rather than being stopped by the game
    bool endedItself(int p) const { return !stopped[p]; }
    // Which song it is: moves with each one started on the player
    unsigned songId[16] = {};
    // Moves with each command for the player's tracks (their volume, which of them are heard)
    unsigned trackCommands[16] = {};
    // Game frames since the song was started
    int age[16] = {};

    // While steady music plays, the songs it plays are silenced in the game (so the game's sound is
    // just the effects), and given back their volume after. gameVolume: what the game last asked for.
    // Once a frame. A song goes silent over a few frames, not at once (which clicks), but for those
    // in atOnce, which have hardly begun.
    void mute(melonDS::u32 wanted, melonDS::u32 atOnce);
    // The songs' own volumes put back for a moment (a state being saved), then silenced again.
    void lendVolumes(bool give);
    melonDS::s16 gameVolume[16] = {};
    melonDS::u32 mutedPlayers = 0;

private:
    static void onSend(void* user, melonDS::u32 word);
    void commands(melonDS::u32 cmd);
    int tracks(melonDS::u32 base, melonDS::u32 offset);
    melonDS::u8* ram(melonDS::u32 addr);
    melonDS::u32 read32(melonDS::u32 addr);

    melonDS::NDS* nds = nullptr;
    bool seen[16] = {};
    unsigned searchWait = 0;
    bool started[16] = {}, stopped[16] = {};
    static constexpr int MuteSteps = 6;
    int muteStep[16] = {};
    melonDS::u8* mutedAt = nullptr;
    melonDS::s16 lent[16] = {};
    bool fixAfterLoad = false;
};

// A small single-producer/single-consumer queue of stereo frames.
class StereoRing
{
public:
    explicit StereoRing(int capacityFrames);
    int write(const melonDS::s16* data, int frames);
    int read(melonDS::s16* data, int frames);
    int size() const;
    void drop(int frames);
    // Positions count every frame ever written or read. Dropping to one already read does nothing.
    melonDS::u64 written() const { return writePos.load(std::memory_order_acquire); }
    melonDS::u64 position() const { return readPos.load(std::memory_order_acquire); }
    void dropTo(melonDS::u64 pos);

private:
    std::vector<melonDS::s16> buffer;
    int capacity;
    std::atomic<melonDS::u64> writePos { 0 };
    std::atomic<melonDS::u64> readPos { 0 };
};

class SteadyMusic
{
public:
    SteadyMusic();
    ~SteadyMusic();

    void attach(melonDS::NDS* live);
    void detach();
    // After a state is loaded, a rewind or a reset.
    void reset();
    // After each of the game's frames, on the emulation thread.
    // enabled: the setting. fast: fast forward is on. A song taken during fast forward plays on
    // after it, until the game changes songs: the game's own is further along by then, and going
    // over to it would skip ahead.
    void update(bool enabled, bool fast, int audioInterpolation);
    void lendVolumes(bool give) { watcher.lendVolumes(give); }

    // Two songs at most: the area's (or the battle's), and a jingle the game pauses it for. Each
    // has a copy of the console to itself and a queue of its own, read by the audio thread.
    enum class Mode { Off, Hold, Play };
    struct Voice
    {
        StereoRing ring { 16384 };
        std::atomic<Mode> mode { Mode::Off };
        // Where the current song begins in the queue (what is before belongs to the last one)
        std::atomic<melonDS::u64> start { 0 };
        // Taken as the song began: its first note is not to be faded in
        std::atomic<bool> fromStart { false };

        std::unique_ptr<melonDS::NDS> copy;
        int player = -1;
        unsigned songId = 0;
        unsigned trackCommands = 0;
        int updates = 0;        // the game's frames since it was taken
        int gameFrames = 0;     // the game's frames the song has played for
        int copyFrames = 0;     // the copy's
        int lastFrame = 0;      // the copy's frame to stop at, once the game is done with the song (0: not yet)
        int silentFrames = 0;
        int interpolation = -1;
    };
    static constexpr int VoiceCount = 2;
    Voice& voice(int i) { return voices[i]; }

private:
    void prepare(Voice& v);
    bool begin(Voice& v, int player);
    bool take(Voice& v);
    void run(Voice& v, int audioInterpolation);
    int frame(Voice& v, melonDS::s16* out, int maxFrames);
    melonDS::u8* copyPlayers(Voice& v);
    void mirrorVolumes(Voice& v);
    SoundCommandWatcher::Song inGame(const Voice& v) const;
    void stop(Voice*& v);
    void stopAll();

    melonDS::NDS* live = nullptr;
    SoundCommandWatcher watcher;
    std::vector<melonDS::u8> state;
    std::vector<melonDS::s16> frameBuffer;
    Voice voices[VoiceCount];
    Voice* song = nullptr;
    Voice* jingle = nullptr;
    unsigned gaveUp[16] = {};   // songs left to the game, by their id

    // A song is kept this far ahead of the ear (sound frames, 133 ms), so that a stutter of the
    // emulation is not heard in it.
    static constexpr int ReserveFrames = 6400;
    // A copy's frames run at most after one of the game's, while catching up
    static constexpr int MaxCatchUp = 4;
    // A song this young (the game's frames) is taken as from its beginning. The commands that follow
    // its start are waited for this long before its sound is made.
    static constexpr int YoungFrames = 6;
    static constexpr int StartWait = 3;
    // A jingle over in the game within this many of its frames is played to its end, and the
    // song under it waits; and frames more for its last notes to die away.
    static constexpr int JingleFrames = 480;
    static constexpr int ReleaseFrames = 12;
    // Copy frames in a row with nothing to hear before giving the game's own sound back
    static constexpr int SilentGiveUpFrames = 45;
    static constexpr int SilentStartGiveUpFrames = 180;
};

}

#endif //MELONDS_STEADYMUSIC_H
