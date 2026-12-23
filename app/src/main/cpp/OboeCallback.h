#ifndef MELONDS_OBOECALLBACK_H
#define MELONDS_OBOECALLBACK_H

#include <oboe/Oboe.h>
#include <fstream>
#include <vector>
#include "MelonInstance.h"
#include "TimeStretcher.h"

class OboeCallback : public oboe::AudioStreamCallback {
private:
    int _volume;
    void (*onErrorCallback)(void);
    std::ostream* _recordingStream;
    float audioSampleFrac;

    // Fast-forward audio: time-stretch the extra audio so it plays faster at the
    // normal pitch, instead of having chunks dropped (crackling).
    bool wasFastForwarding;
    float ffSampleFrac;
    float ffSmoothedRatio;
    int ffElapsedFrames;
    std::vector<melonDS::s16> ffBuffer;
    TimeStretcher ffStretcher;
    // Steady fast forward music: the copy console's song at normal speed (SteadyMusic.h)
    enum class SteadyState { Off, Filling, Playing, FadingOut };
    SteadyState steadyState;
    melonDS::u64 steadySong;    // where the song being played begins in its queue
    int steadyFadeIn;           // frames of the fade in still to go
    int steadyFadeOut;          // frames of the fade out still to go
    std::vector<melonDS::s16> steadyBuffer;
    // The game's own sound: a jump in it (fast forward switched, audio dropped or run out) is
    // smoothed over instead of clicking
    bool gameSoundJumped;
    bool gameSoundPresent;
    int smoothLeft;
    int smoothOffset[2];
    int lastGameSample[2];

public:
    std::weak_ptr<MelonDSAndroid::MelonInstance> activeInstance;

    OboeCallback(int volume, void (*onErrorCallback)(void)) : OboeCallback(volume, onErrorCallback, nullptr) { };
    OboeCallback(int volume, void (*onErrorCallback)(void), std::ostream* recordingStream);
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream *stream, void *audioData, int32_t numFrames) override;
    void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result result) override;

private:
    int getNumSamplesOut(int len);
    int stretchGameAudio(MelonDSAndroid::MelonInstance* instance, melonDS::s16* out, int numFrames);
    int readNormalAudio(MelonDSAndroid::MelonInstance* instance, melonDS::s16* out, int numFrames);
    void mixSteadyMusic(MelonDSAndroid::MelonInstance* instance, melonDS::s16* out, int numFrames);
    void smoothGameSound(melonDS::s16* out, int numFrames, bool present);
    void discardAudioBacklog(MelonDSAndroid::MelonInstance* instance, int keepFrames);
};


#endif //MELONDS_OBOECALLBACK_H
