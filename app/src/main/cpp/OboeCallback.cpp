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

OboeCallback::OboeCallback(int volume, void (*onErrorCallback)(void), std::ostream* recordingStream) : _volume(volume), onErrorCallback(onErrorCallback), _recordingStream(recordingStream) {
    audioSampleFrac = 0;
    wasFastForwarding = false;
    ffSampleFrac = 0;
    ffSmoothedRatio = 0;
    ffElapsedFrames = 0;
    steadyWasActive = false;
    steadyPrimed = false;
    ffBuffer.resize(FF_MAX_READ_FRAMES * 2);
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

    int num_out;

    if (isFastForwardEnabled)
    {
        wasFastForwarding = true;
        num_out = readFastForwardAudio(currentInstance.get(), (s16*) audioData, len);

        if (num_out < 1)
        {
            memset(audioData, 0, len * sizeof(s16) * 2);
            return oboe::DataCallbackResult::Continue;
        }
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
            MelonDSAndroid::StereoRing& steadyRing = currentInstance->steadyMusicOutput();
            steadyRing.drop(steadyRing.size());
            steadyWasActive = false;
            steadyPrimed = false;
        }
        else if (currentInstance->getAudioOutputSize() > NORMAL_MAX_BACKLOG_FRAMES)
        {
            // The core's audio buffer is bigger than before (to hold fast-forward audio).
            // At normal speed, keep the queued audio as short as the original buffer
            // allowed, so the sound never lags behind the game.
            discardAudioBacklog(currentInstance.get(), NORMAL_MAX_BACKLOG_FRAMES * 3 / 4);
        }

        int len_in = getNumSamplesOut(len);
        if (len_in > numFrames) len_in = numFrames;

        int num_in = currentInstance->readAudioOutput((s16*) audioData, len_in);

        if (num_in < 1)
        {
            memset(audioData, 0, len * sizeof(s16) * 2);
            return oboe::DataCallbackResult::Continue;
        }

        if (num_in < len_in)
        {
            int last = num_in - 1;

            for (int i = num_in; i < len_in; i++)
                ((u32*)audioData)[i] = ((u32*)audioData)[last];
        }

        num_out = len_in;
    }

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

int OboeCallback::readFastForwardAudio(MelonDSAndroid::MelonInstance* instance, s16* out, int numFrames)
{
    if (instance->isSteadyMusicActive())
    {
        // Steady music: the song plays at normal speed from the copy console; the game's own
        // sped-up sound is not played.
        discardAudioBacklog(instance, 0);
        if (!steadyWasActive)
        {
            steadyWasActive = true;
            steadyPrimed = false;
            ffStretcher.reset();
            ffSmoothedRatio = 0;
        }

        MelonDSAndroid::StereoRing& ring = instance->steadyMusicOutput();
        int queued = ring.size();
        // Keep the music close to the game: never more than ~0.1 s queued
        if (queued > 4800)
        {
            ring.drop(queued - 2400);
            queued = 2400;
        }
        // Start once a little has queued, so the first callbacks don't run dry
        if (!steadyPrimed)
        {
            if (queued < numFrames + 1600)
            {
                memset(out, 0, numFrames * sizeof(s16) * 2);
                return numFrames;
            }
            steadyPrimed = true;
        }

        int got = ring.read(out, numFrames);
        if (got < numFrames)
        {
            memset(out + got * 2, 0, (numFrames - got) * sizeof(s16) * 2);
            steadyPrimed = false;
        }
        return numFrames;
    }

    if (steadyWasActive)
    {
        // Back to the time-stretched game sound (no song, or a song the copy can't follow)
        steadyWasActive = false;
        steadyPrimed = false;
        ffStretcher.reset();
        ffSmoothedRatio = 0;
        discardAudioBacklog(instance, 0);
        MelonDSAndroid::StereoRing& ring = instance->steadyMusicOutput();
        ring.drop(ring.size());
    }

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
