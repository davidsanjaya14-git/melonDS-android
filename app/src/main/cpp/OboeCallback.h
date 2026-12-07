#ifndef MELONDS_OBOECALLBACK_H
#define MELONDS_OBOECALLBACK_H

#include <oboe/Oboe.h>
#include <fstream>
#include <vector>
#include "MelonInstance.h"

class OboeCallback : public oboe::AudioStreamCallback {
private:
    int _volume;
    void (*onErrorCallback)(void);
    std::ostream* _recordingStream;
    float audioSampleFrac;

    // Fast-forward audio: read more samples than the output needs and squeeze
    // them into the output buffer, so the sound plays faster (higher pitch)
    // instead of having chunks dropped (crackling).
    bool wasFastForwarding;
    float ffSampleFrac;
    float ffSmoothedRatio;
    int ffElapsedFrames;
    std::vector<melonDS::s16> ffBuffer;

public:
    std::weak_ptr<MelonDSAndroid::MelonInstance> activeInstance;

    OboeCallback(int volume, void (*onErrorCallback)(void)) : OboeCallback(volume, onErrorCallback, nullptr) { };
    OboeCallback(int volume, void (*onErrorCallback)(void), std::ostream* recordingStream);
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream *stream, void *audioData, int32_t numFrames) override;
    void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result result) override;

private:
    int getNumSamplesOut(int len);
    int readFastForwardAudio(MelonDSAndroid::MelonInstance* instance, melonDS::s16* out, int numFrames);
    void discardAudioBacklog(MelonDSAndroid::MelonInstance* instance, int keepFrames);
};


#endif //MELONDS_OBOECALLBACK_H
