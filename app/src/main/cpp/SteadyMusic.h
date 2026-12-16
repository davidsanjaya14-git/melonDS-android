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
// which of the 16 sequence players play a song, and a count that moves when a song starts or stops.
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

    melonDS::u32 musicOn = 0;
    unsigned musicEvent = 0;
    melonDS::u32 streamChannels = 0, sampleChannels = 0;
    melonDS::u8* players = nullptr;

    // While steady music plays, the game's own songs are silenced (so its sound is just the
    // effects), and given back their volume after. gameVolume: what the game last asked for.
    void setMuted(bool on);
    // Whether one of the songs is playing in the game now (started, and not paused)
    bool songSounding() const;
    void applyMute();
    melonDS::s16 gameVolume[16] = {};
    melonDS::u32 mutedPlayers = 0;

private:
    static void onSend(void* user, melonDS::u32 word);
    void commands(melonDS::u32 cmd);
    int tracks(melonDS::u32 base, melonDS::u32 offset);
    bool song(int p) const;
    melonDS::u8* ram(melonDS::u32 addr);
    melonDS::u32 read32(melonDS::u32 addr);

    melonDS::NDS* nds = nullptr;
    bool seen[16] = {};
    unsigned searchWait = 0;
    bool muted = false;
    melonDS::u8* mutedAt = nullptr;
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
    void update(bool wanted, int audioInterpolation);

    // Read by the audio thread.
    bool isActive() const { return active.load(std::memory_order_acquire); }
    StereoRing& output() { return ring; }

private:
    bool begin();
    int frame(melonDS::s16* out, int maxFrames);
    void mirrorVolumes();
    void quietChannels(melonDS::u32 channels);
    void end();

    melonDS::NDS* live = nullptr;
    SoundCommandWatcher watcher;
    std::unique_ptr<melonDS::NDS> copy;
    std::vector<melonDS::u8> state;
    std::vector<melonDS::s16> frameBuffer;
    StereoRing ring;
    std::atomic<bool> active { false };

    static constexpr int SettleFrames = 60;
    // Copy frames in a row with nothing to hear before giving the game's own sound back
    static constexpr int SilentGiveUpFrames = 45;
    int silentFrames = 0;
    // Game frames to wait for a new song to start playing before leaving it to the game
    static constexpr int NotSoundingGiveUpFrames = 600;
    int notSoundingFrames = 0;
    bool playing = false;
    bool gaveUp = false;
    int wait = 0;
    int findWait = 0;
    unsigned event = 0;
    double due = 0, lastMs = 0;
    melonDS::u32 cnt[16] = {};
    int interpolation = -1;
};

}

#endif //MELONDS_STEADYMUSIC_H
