#ifndef MELONDS_TIMESTRETCHER_H
#define MELONDS_TIMESTRETCHER_H

#include <cstdint>
#include <vector>

/**
 * Pitch-preserving time compression for interleaved stereo s16 audio (WSOLA).
 *
 * Audio is cut into short overlapping grains that are cross-faded together. To play
 * faster, the read position advances faster than the write position; each new grain
 * is placed where its waveform best matches the end of the previous one, so the
 * joins are smooth and the pitch stays the same as at normal speed.
 */
class TimeStretcher
{
public:
    TimeStretcher();

    void reset();

    // Append input frames (interleaved stereo).
    void push(const int16_t* frames, int numFrames);

    // Produce up to numFrames output frames, reading input `speed` times faster than
    // it writes. Returns how many frames were produced (fewer if input ran out).
    int pull(int16_t* out, int numFrames, float speed);

    // Input frames queued but not yet consumed.
    int pendingInputFrames() const;

    // Drop queued input so that at most maxFrames remain (keeps the newest audio).
    void trimInput(int maxFrames);

private:
    static constexpr int GRAIN = 1024;          // grain length (frames), ~21 ms at 48 kHz
    static constexpr int HOP = GRAIN / 2;       // output hop: 50 % overlap
    static constexpr int SEEK = 384;            // search range (frames) for the best join
    static constexpr int SEEK_STEP = 2;         // coarse search step
    static constexpr int CORR_LEN = 256;        // frames compared when matching waveforms

    bool synthesizeGrain(float speed);
    int findBestOffset(int nominal) const;
    void compactInput();

    std::vector<float> input;       // interleaved stereo
    int inputStart;                 // first valid frame index in `input`
    int inputFrames;                // total frames stored (including consumed ones before inputStart)

    double nominalPos;              // where the next grain would start at exact speed (frame index in `input`)
    int prevGrainStart;             // start of the previous grain (frame index), -1 if none

    std::vector<float> overlap;     // second half of the previous windowed grain (HOP stereo frames)
    std::vector<float> ready;       // produced output waiting to be pulled (interleaved)
    int readyPos;

    std::vector<float> window;
};

#endif //MELONDS_TIMESTRETCHER_H
