#include "OboeCallback.h"
#include "types.h"
#include "Platform.h"
#include "SPU.h"
#include <algorithm>
#include <cmath>

using namespace melonDS;

#define INTERNAL_FRAME_RATE 59.8260982880808f

// Fast-forward state owned by the emulation thread (MelonDSAndroidJNI.cpp)
extern bool isFastForwardEnabled;
extern float fastForwardSpeedMultiplier;
extern float fps;

// Upper bound of frames read from the core in a single callback while fast-forwarding
static constexpr int FF_MAX_READ_FRAMES = 16384;
// Size of the core's original audio buffer (frames). Backlog beyond this at normal speed is dropped.
static constexpr int NORMAL_MAX_BACKLOG_FRAMES = 2048;
// Base audio backlog to keep while fast-forwarding
static constexpr float FF_TARGET_BACKLOG_FRAMES = 3648.0f; // ~2 emulated frames + one time-stretch grain and search window
// Max audio (frames) allowed to queue in the time-stretcher
static constexpr int FF_MAX_PENDING_FRAMES = 32768;
// How long (output frames, 0.75 s) to wait after fast-forward starts before trusting the measured FPS
static constexpr int FF_MEASUREMENT_DELAY_FRAMES = 36000;
// Steady music: queued before a song starts (besides one callback's worth), its fades, and the
// length over which a jump in the game's sound is smoothed (output frames)
static constexpr int STEADY_START_FRAMES = 3200;
static constexpr int STEADY_FADE_IN_FRAMES = 1440;
static constexpr int STEADY_FADE_OUT_FRAMES = 2880;
// (shorter where the song itself begins, is held or goes on)
static constexpr int STEADY_QUICK_FADE_FRAMES = 240;
static constexpr int STEADY_HOLD_FADE_FRAMES = 960;
static constexpr int SMOOTH_FRAMES = 240;

OboeCallback::OboeCallback(int volume, void (*onErrorCallback)(void), std::ostream* recordingStream) : _volume(volume), onErrorCallback(onErrorCallback), _recordingStream(recordingStream) {
    audioSampleFrac = 0;
    wasFastForwarding = false;
    ffSampleFrac = 0;
    ffSmoothedRatio = 0;
    ffElapsedFrames = 0;
    gameSoundJumped = false;
    gameSoundPresent = false;
    smoothLeft = 0;
    smoothOffset[0] = smoothOffset[1] = 0;
    lastGameSample[0] = lastGameSample[1] = 0;
    ffBuffer.resize(FF_MAX_READ_FRAMES * 2);
    steadyBuffer.resize(FF_MAX_READ_FRAMES * 2);
}

oboe::DataCallbackResult
OboeCallback::onAudioReady(oboe::AudioStream *stream, void *audioData, int32_t numFrames) {
    auto currentInstance = activeInstance.lock();

    if (!currentInstance)
    {
        memset(audioData, 0, numFrames * sizeof(u16) * 2);
        return oboe::DataCallbackResult::Continue;
    }

    int len = numFrames;

    double skew = std::clamp(60.0 / INTERNAL_FRAME_RATE, 0.995, 1.005);
    currentInstance->setAudioOutputSkew(skew);

    s16* out = (s16*) audioData;
    int produced;

    if (isFastForwardEnabled)
    {
        if (!wasFastForwarding)
            gameSoundJumped = true;
        wasFastForwarding = true;
        // The game's own sound, time-stretched (with steady music on, the game's songs are muted in
        // it, so this is just its sound effects: menus, items, moves, cries).
        produced = stretchGameAudio(currentInstance.get(), out, len);
    }
    else
    {
        if (wasFastForwarding)
        {
            // Fast-forward just ended: drop the audio that piled up so the sound
            // doesn't lag behind the game afterwards.
            wasFastForwarding = false;
            ffSampleFrac = 0;
            ffSmoothedRatio = 0;
            ffElapsedFrames = 0;
            ffStretcher.reset();
            discardAudioBacklog(currentInstance.get(), len * 2);
            gameSoundJumped = true;
        }
        else if (currentInstance->getAudioOutputSize() > NORMAL_MAX_BACKLOG_FRAMES)
        {
            // The core's audio buffer is bigger than before (to hold fast-forward audio).
            // At normal speed, keep the queued audio as short as the original buffer
            // allowed, so the sound never lags behind the game.
            discardAudioBacklog(currentInstance.get(), NORMAL_MAX_BACKLOG_FRAMES * 3 / 4);
            gameSoundJumped = true;
        }

        produced = readNormalAudio(currentInstance.get(), out, len);
    }

    if (produced < 1)
        memset(out, 0, len * sizeof(s16) * 2);
    smoothGameSound(out, len, produced > 0);
    for (int i = 0; i < MelonDSAndroid::SteadyMusic::VoiceCount; i++)
        mixSteadyMusic(currentInstance->steadyMusicVoice(i), steadyVoices[i], out, len);
    const int num_out = len;

    if (_volume < 256)
    {
        s16* samples = (s16*) audioData;
        for (int i = 0; i < num_out * 2; i++)
            samples[i] = ((s32) samples[i] * _volume) >> 8;
    }

    if (_recordingStream) [[unlikely]]
        _recordingStream->write((char*) audioData, numFrames * sizeof(s16) * 2);

    return oboe::DataCallbackResult::Continue;
}

int OboeCallback::readNormalAudio(MelonDSAndroid::MelonInstance* instance, s16* out, int numFrames)
{
    int len_in = getNumSamplesOut(numFrames);
    if (len_in > numFrames) len_in = numFrames;

    int num_in = instance->readAudioOutput(out, len_in);
    if (num_in < 1)
        return 0;

    for (int i = num_in; i < numFrames; i++)
    {
        out[i * 2] = out[(num_in - 1) * 2];
        out[i * 2 + 1] = out[(num_in - 1) * 2 + 1];
    }

    return numFrames;
}

// Where the game's sound jumps, the difference is added at first and let go over a few milliseconds.
void OboeCallback::smoothGameSound(s16* out, int numFrames, bool present)
{
    if (gameSoundJumped || present != gameSoundPresent)
    {
        for (int c = 0; c < 2; c++)
            smoothOffset[c] = lastGameSample[c] - out[c];
        smoothLeft = SMOOTH_FRAMES;
    }
    gameSoundJumped = false;
    gameSoundPresent = present;

    for (int i = 0; i < numFrames && smoothLeft > 0; i++, smoothLeft--)
        for (int c = 0; c < 2; c++)
            out[i * 2 + c] = (s16) std::clamp(out[i * 2 + c] + smoothOffset[c] * smoothLeft / SMOOTH_FRAMES, -32768, 32767);

    for (int c = 0; c < 2; c++)
        lastGameSample[c] = out[(numFrames - 1) * 2 + c];
}

// A song at normal speed from its copy console, mixed in: faded in when it is taken from the
// game, and faded out when the game changes songs. A song held keeps what is queued of it.
void OboeCallback::mixSteadyMusic(MelonDSAndroid::SteadyMusic::Voice& voice, SteadyVoice& own, s16* out, int numFrames)
{
    typedef MelonDSAndroid::SteadyMusic::Mode Mode;
    MelonDSAndroid::StereoRing& ring = voice.ring;
    const Mode mode = voice.mode.load(std::memory_order_acquire);
    const u64 song = voice.start.load(std::memory_order_acquire);

    if ((own.state == SteadyState::Filling || own.state == SteadyState::Playing) && (mode != Mode::Play || song != own.song))
    {
        if (own.state == SteadyState::Playing)
        {
            own.state = SteadyState::FadingOut;
            own.fadeOut = own.fadeOutLength = mode == Mode::Hold ? STEADY_HOLD_FADE_FRAMES : STEADY_FADE_OUT_FRAMES;
            own.resuming = true;
        }
        else
            own.state = SteadyState::Off;
    }

    if (own.state == SteadyState::Off)
    {
        if (mode == Mode::Off)
            ring.drop(ring.size());
        if (mode != Mode::Play)
            return;
        if (song != own.song)
        {
            ring.dropTo(song);
            own.song = song;
            own.resuming = false;
        }
        own.state = SteadyState::Filling;
    }

    // Started once some is queued, so that it doesn't run dry at once
    if (own.state == SteadyState::Filling)
    {
        if (ring.size() < numFrames + STEADY_START_FRAMES)
            return;
        own.state = SteadyState::Playing;
        own.fadeIn = own.fadeInLength = own.resuming ? STEADY_HOLD_FADE_FRAMES
            : voice.fromStart.load(std::memory_order_acquire) ? STEADY_QUICK_FADE_FRAMES : STEADY_FADE_IN_FRAMES;
        own.resuming = true;
    }

    int want = std::min(numFrames, (int) steadyBuffer.size() / 2);
    if (own.state == SteadyState::FadingOut)
    {
        want = std::min(want, own.fadeOut);
        // (Up to where the next song begins, if it is there already)
        if (song != own.song)
            want = song > ring.position() ? (int) std::min<u64>(want, song - ring.position()) : 0;
    }
    const int got = ring.read(steadyBuffer.data(), want);
    const bool ranOut = got < want;

    for (int i = 0; i < got; i++)
    {
        float gain = 1.0f;
        if (own.fadeIn > 0)
            gain = 1.0f - (float) own.fadeIn-- / own.fadeInLength;
        if (own.state == SteadyState::FadingOut)
            gain *= (float) own.fadeOut-- / own.fadeOutLength;
        if (ranOut)
            gain *= std::min(1.0f, (float) (got - i) / SMOOTH_FRAMES);
        for (int c = 0; c < 2; c++)
            out[i * 2 + c] = (s16) std::clamp(out[i * 2 + c] + (int) std::lrintf(steadyBuffer[i * 2 + c] * gain), -32768, 32767);
    }

    if (own.state == SteadyState::FadingOut)
    {
        if (own.fadeOut <= 0 || got < numFrames)
            own.state = SteadyState::Off;
    }
    else if (ranOut)
        own.state = SteadyState::Filling;
}

int OboeCallback::stretchGameAudio(MelonDSAndroid::MelonInstance* instance, s16* out, int numFrames)
{
    // Move everything the core has produced into the time-stretcher, so the core's
    // own buffer never overflows (which is what used to cause the crackling).
    int available = instance->getAudioOutputSize();
    while (available > 0)
    {
        int chunk = std::min(available, FF_MAX_READ_FRAMES);
        int got = instance->readAudioOutput(ffBuffer.data(), chunk);
        if (got < 1)
            break;

        ffStretcher.push(ffBuffer.data(), got);
        available -= got;
    }
    // Safety net: never let more than ~0.7 s of audio pile up
    ffStretcher.trimInput(FF_MAX_PENDING_FRAMES);

    // How fast is the game actually running? The measured FPS only refreshes every
    // 30 frames, so right after fast-forward starts, trust the configured multiplier.
    // After that, use the measured speed (capped at the multiplier) so slower devices
    // that can't reach the target speed don't run out of audio.
    if (ffElapsedFrames <= FF_MEASUREMENT_DELAY_FRAMES)
        ffElapsedFrames += numFrames;
    bool measurementFresh = ffElapsedFrames > FF_MEASUREMENT_DELAY_FRAMES;
    float measuredSpeed = fps / INTERNAL_FRAME_RATE;
    if (!std::isfinite(measuredSpeed) || measuredSpeed <= 0)
        measuredSpeed = 1.0f;

    float speed;
    if (fastForwardSpeedMultiplier > 0)
        speed = measurementFresh ? std::min(fastForwardSpeedMultiplier, measuredSpeed) : fastForwardSpeedMultiplier;
    else
        speed = measuredSpeed;
    speed = std::clamp(speed, 1.0f, 8.0f);

    // Steer the playback speed by how much audio is queued so the queue neither
    // grows (audio lagging behind) nor runs dry (gaps).
    int pending = ffStretcher.pendingInputFrames();
    float targetBacklog = FF_TARGET_BACKLOG_FRAMES + (float) numFrames * speed;
    float correction = 1.0f + 0.35f * (((float) pending - targetBacklog) / targetBacklog);
    correction = std::clamp(correction, 0.75f, 1.5f);

    float ratio = speed * correction;
    if (ffSmoothedRatio <= 0)
        ffSmoothedRatio = ratio;
    else
        ffSmoothedRatio += (ratio - ffSmoothedRatio) * 0.15f;

    // Time-stretch: plays `ffSmoothedRatio` times faster while keeping the normal pitch
    int produced = ffStretcher.pull(out, numFrames, ffSmoothedRatio);
    if (produced < 1)
        return 0;

    if (produced < numFrames)
        memset(out + produced * 2, 0, (numFrames - produced) * sizeof(s16) * 2);

    return numFrames;
}

void OboeCallback::discardAudioBacklog(MelonDSAndroid::MelonInstance* instance, int keepFrames)
{
    int available = instance->getAudioOutputSize();
    int toDrop = available - keepFrames;

    while (toDrop > 0)
    {
        int chunk = std::min(toDrop, FF_MAX_READ_FRAMES);
        int dropped = instance->readAudioOutput(ffBuffer.data(), chunk);
        if (dropped < 1)
            break;

        toDrop -= dropped;
    }
}

void OboeCallback::onErrorAfterClose(oboe::AudioStream* stream, oboe::Result result)
{
    if (result == oboe::Result::ErrorDisconnected && onErrorCallback != nullptr) {
        onErrorCallback();
    }
}

int OboeCallback::getNumSamplesOut(int len)
{
    // TODO: adjust to game speed
    float f_len_in = len /* * (curFPS/60.0)*/;
    f_len_in += audioSampleFrac;
    int len_in = (int) floor(f_len_in);
    audioSampleFrac = f_len_in - len_in;

    return len_in;
}
