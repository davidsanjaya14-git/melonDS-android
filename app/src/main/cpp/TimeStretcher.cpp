#include "TimeStretcher.h"
#include <algorithm>
#include <cmath>

TimeStretcher::TimeStretcher()
{
    window.resize(GRAIN);
    // Periodic Hann window: two of them overlapped by 50 % sum to exactly 1.
    for (int i = 0; i < GRAIN; i++)
        window[i] = 0.5f - 0.5f * std::cos(2.0f * 3.14159265358979f * (float) i / (float) GRAIN);

    // Reserve up front so the audio thread rarely has to allocate
    input.reserve(65536 * 2);
    ready.reserve(8192 * 2);

    reset();
}

void TimeStretcher::reset()
{
    input.clear();
    inputStart = 0;
    inputFrames = 0;
    nominalPos = 0;
    prevGrainStart = -1;
    overlap.assign(HOP * 2, 0.0f);
    ready.clear();
    readyPos = 0;
}

void TimeStretcher::push(const int16_t* frames, int numFrames)
{
    if (numFrames <= 0)
        return;

    input.reserve(input.size() + numFrames * 2);
    for (int i = 0; i < numFrames * 2; i++)
        input.push_back((float) frames[i]);

    inputFrames += numFrames;
}

int TimeStretcher::pendingInputFrames() const
{
    int pending = inputFrames - (int) nominalPos;
    return pending > 0 ? pending : 0;
}

void TimeStretcher::trimInput(int maxFrames)
{
    int pending = pendingInputFrames();
    if (pending > maxFrames)
        nominalPos = (double) (inputFrames - maxFrames);
}

int TimeStretcher::findBestOffset(int nominal) const
{
    // Compare candidates against the natural continuation of the previous grain over
    // the region where the two grains overlap.
    const int target = prevGrainStart + HOP;
    const float* t = &input[target * 2];

    auto score = [&](int start) -> float {
        const float* c = &input[start * 2];
        float dot = 0.0f;
        float energy = 1e-3f;
        for (int j = 0; j < HOP; j += 2)
        {
            float cl = c[j * 2];
            float cr = c[j * 2 + 1];
            dot += t[j * 2] * cl + t[j * 2 + 1] * cr;
            energy += cl * cl + cr * cr;
        }
        return dot / std::sqrt(energy);
    };

    int lowest = std::max(inputStart, nominal - SEEK);
    int highest = std::min(inputFrames - GRAIN, nominal + SEEK);
    if (highest < lowest)
        return std::clamp(nominal, inputStart, std::max(inputStart, inputFrames - GRAIN));

    int best = std::clamp(nominal, lowest, highest);
    float bestScore = score(best);

    for (int start = lowest; start <= highest; start += SEEK_STEP)
    {
        float s = score(start);
        if (s > bestScore)
        {
            bestScore = s;
            best = start;
        }
    }

    // Refine around the coarse result
    for (int start = std::max(lowest, best - SEEK_STEP + 1); start <= std::min(highest, best + SEEK_STEP - 1); start++)
    {
        float s = score(start);
        if (s > bestScore)
        {
            bestScore = s;
            best = start;
        }
    }

    return best;
}

bool TimeStretcher::synthesizeGrain(float speed)
{
    int nominal = (int) nominalPos;
    int start;

    if (prevGrainStart < 0)
    {
        if (nominal + GRAIN > inputFrames)
            return false;
        start = nominal;
    }
    else
    {
        // Need the whole search window available so the result doesn't depend on timing
        if (nominal + SEEK + GRAIN > inputFrames)
            return false;
        start = findBestOffset(nominal);
    }

    const float* grain = &input[start * 2];
    size_t base = ready.size();
    ready.resize(base + HOP * 2);

    for (int i = 0; i < HOP; i++)
    {
        float w = window[i];
        ready[base + i * 2] = overlap[i * 2] + grain[i * 2] * w;
        ready[base + i * 2 + 1] = overlap[i * 2 + 1] + grain[i * 2 + 1] * w;
    }
    for (int i = 0; i < HOP; i++)
    {
        float w = window[HOP + i];
        overlap[i * 2] = grain[(HOP + i) * 2] * w;
        overlap[i * 2 + 1] = grain[(HOP + i) * 2 + 1] * w;
    }

    prevGrainStart = start;
    nominalPos += (double) HOP * (double) speed;

    compactInput();
    return true;
}

void TimeStretcher::compactInput()
{
    // Oldest frame still needed: the previous grain's continuation, or the search window
    int needed = (int) nominalPos - SEEK;
    if (prevGrainStart >= 0)
        needed = std::min(needed, prevGrainStart + HOP);
    needed = std::max(needed, 0);
    needed = std::min(needed, inputFrames);
    inputStart = std::max(inputStart, needed);

    // Physically drop old frames once enough have piled up
    if (inputStart >= 8192)
    {
        int drop = inputStart;
        input.erase(input.begin(), input.begin() + drop * 2);
        inputFrames -= drop;
        inputStart = 0;
        nominalPos -= drop;
        if (prevGrainStart >= 0)
            prevGrainStart -= drop;
    }
}

int TimeStretcher::pull(int16_t* out, int numFrames, float speed)
{
    speed = std::clamp(speed, 0.5f, 8.0f);

    while ((int) (ready.size() / 2) - readyPos < numFrames)
    {
        if (!synthesizeGrain(speed))
            break;
    }

    int available = (int) (ready.size() / 2) - readyPos;
    int produced = std::min(available, numFrames);

    for (int i = 0; i < produced * 2; i++)
    {
        float v = ready[readyPos * 2 + i];
        v = std::clamp(v, -32768.0f, 32767.0f);
        out[i] = (int16_t) std::lrintf(v);
    }
    readyPos += produced;

    // Drop consumed output
    if (readyPos >= 4096)
    {
        ready.erase(ready.begin(), ready.begin() + readyPos * 2);
        readyPos = 0;
    }

    return produced;
}
