#include "FrameQueue.h"
#include <Platform.h>

FrameQueue::FrameQueue()
{
    for (auto& frame : frames)
    {
        freeQueue.push(&frame);
    }
}

Frame* FrameQueue::getRenderFrame()
{
    std::unique_lock lock(frameLock);

    Frame* frame;

    // If there are no free frames, use oldest present frame
    if (freeQueue.empty())
    {
        frame = presentQueue.back();
        presentQueue.pop_back();
    }
    else
    {
        frame = freeQueue.front();
        freeQueue.pop();
    }

    return frame;
}

Frame* FrameQueue::getPresentFrame(std::optional<std::chrono::time_point<std::chrono::steady_clock>> deadline)
{
    std::unique_lock lock(frameLock);
    trackDisplayRate();

    if (sequential)
    {
        if (presentQueue.empty())
            return previousFrame;

        while (presentQueue.size() > MAX_SEQUENTIAL_BACKLOG)
        {
            freeQueue.push(presentQueue.back());
            presentQueue.pop_back();
        }

        if (previousFrame)
            freeQueue.push(previousFrame);

        // The oldest one
        previousFrame = presentQueue.back();
        presentQueue.pop_back();
        return previousFrame;
    }

    if (presentQueue.empty()) {
        bool hasNewFrame = false;
        if (deadline.has_value())
            hasNewFrame = presentFrameReadyCondition.wait_until(lock, *deadline, [&]{ return !presentQueue.empty(); });

        if (!hasNewFrame)
            return previousFrame;
    }

    if (previousFrame)
    {
        freeQueue.push(previousFrame);
        previousFrame = nullptr;
    }

    Frame* frame = presentQueue.front();
    presentQueue.pop_front();

    for (auto f : presentQueue)
    {
        freeQueue.push(f);
    }

    presentQueue.clear();
    previousFrame = frame;
    return frame;
}

// (Called with the lock held.) A display's rate is taken from how often it asks for a frame, over
// half a second. It counts as fast from 105 a second, with room for a few missed refreshes at 120.
void FrameQueue::trackDisplayRate()
{
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - displayWindowStart).count();
    if (elapsed > 1.0)
    {
        // First frame, or back from a pause
        displayWindowStart = now;
        displayRequests = 0;
        return;
    }

    displayRequests++;
    if (elapsed >= 0.5)
    {
        displayFast = displayRequests / elapsed >= 105.0;
        displayWindowStart = now;
        displayRequests = 0;
    }
}

void FrameQueue::setSequential(bool enabled)
{
    std::unique_lock lock(frameLock);
    sequential = enabled;
}

bool FrameQueue::isDisplayFast()
{
    std::unique_lock lock(frameLock);
    return displayFast;
}

void FrameQueue::validateRenderFrame(Frame* frame, int requiredWidth, int requiredHeight)
{
    if (frame->width != requiredWidth || frame->height != requiredHeight)
    {
        // Update frame texture to have the required size
        if (!frame->frameTexture)
        {
            glGenTextures(1, &frame->frameTexture);
            glBindTexture(GL_TEXTURE_2D, frame->frameTexture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        else
        {
            glBindTexture(GL_TEXTURE_2D, frame->frameTexture);
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, requiredWidth, requiredHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);
        frame->width = requiredWidth;
        frame->height = requiredHeight;
    }
}

void FrameQueue::pushRenderedFrame(Frame* frame)
{
    std::unique_lock lock(frameLock);
    presentQueue.push_front(frame);
    presentFrameReadyCondition.notify_one();
}

void FrameQueue::discardRenderedFrame(Frame* frame)
{
    std::unique_lock lock(frameLock);
    freeQueue.push(frame);
}

void FrameQueue::clear()
{
    std::unique_lock lock(frameLock);

    for (auto f : presentQueue)
    {
        freeQueue.push(f);
    }

    presentQueue.clear();
    previousFrame = nullptr;

    EGLDisplay currentDisplay = eglGetCurrentDisplay();
    for (auto& frame : frames) {
        glDeleteTextures(1, &frame.frameTexture);
        eglDestroySyncKHR(currentDisplay, frame.renderFence);
        eglDestroySyncKHR(currentDisplay, frame.presentFence);
        frame.frameTexture = 0;
        frame.width = 0;
        frame.height = 0;
        frame.renderFence = 0;
        frame.presentFence = 0;
    }
}
