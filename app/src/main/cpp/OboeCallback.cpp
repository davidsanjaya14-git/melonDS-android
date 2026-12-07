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
// Base audio backlog to keep while fast-forwarding (about two emulated frames at 48 kHz)
static constexpr float FF_TARGET_BACKLOG_FRAMES = 1600.0f;
// How long (output frames, 0.75 s) to wait after fast-forward starts before trusting the measured FPS
static constexpr int FF_MEASUREMENT_DELAY_FRAMES = 36000;

OboeCallback::OboeCallback(int volume, void (*onErrorCallback)(void), std::ostream* recordingStream) : _volume(volume), onErrorCallback(onErrorCallback), _recordingStream(recordingStream) {
    audioSampleFrac = 0;
    wasFastForwarding = false;
    ffSampleFrac = 0;
    ffSmoothedRatio = 0;
    ffElapsedFrames = 0;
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
            discardAudioBacklog(currentInstance.get(), len * 2);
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

    // Steer the read rate by how much audio is queued, aiming at about two emulated
    // frames of audio plus one callback. This keeps the queue from overflowing
    // (crackle) or running dry (gaps) when the speed isn't perfectly steady.
    int available = instance->getAudioOutputSize();
    float targetBacklog = FF_TARGET_BACKLOG_FRAMES + (float) numFrames * speed;
    float correction = 1.0f + 0.35f * (((float) available - targetBacklog) / targetBacklog);
    correction = std::clamp(correction, 0.75f, 1.5f);

    float ratio = speed * correction;
    if (ffSmoothedRatio <= 0)
        ffSmoothedRatio = ratio;
    else
        ffSmoothedRatio += (ratio - ffSmoothedRatio) * 0.15f; // smooth out pitch changes

    float wantFloat = (float) numFrames * ffSmoothedRatio + ffSampleFrac;
    int want = (int) wantFloat;
    ffSampleFrac = wantFloat - (float) want;
    want = std::clamp(want, 1, FF_MAX_READ_FRAMES);

    int got = instance->readAudioOutput(ffBuffer.data(), want);
    if (got < 1)
        return 0;

    // Squeeze `got` input frames into `numFrames` output frames. Each output frame
    // is the average of the input frames it covers (a simple low-pass filter, so the
    // sped-up sound isn't harsh).
    const s16* in = ffBuffer.data();
    double step = (double) got / (double) numFrames;

    for (int i = 0; i < numFrames; i++)
    {
        int start = (int) (i * step);
        int end = (int) ((i + 1) * step);
        if (start >= got) start = got - 1;
        if (end > got) end = got;
        if (end <= start) end = start + 1;

        s32 left = 0;
        s32 right = 0;
        for (int j = start; j < end; j++)
        {
            left += in[j * 2];
            right += in[j * 2 + 1];
        }

        int count = end - start;
        out[i * 2] = (s16) (left / count);
        out[i * 2 + 1] = (s16) (right / count);
    }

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
