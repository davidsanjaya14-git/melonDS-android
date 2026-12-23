#ifndef FRAMEQUEUE_H
#define FRAMEQUEUE_H

#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <queue>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include "OpenGLContext.h"
#include "types.h"

using namespace melonDS;

// 9 frames should allow the emulator to run up 8x speed. This includes 8 frames ready to present, plus one frame currently being rendered to.
constexpr std::size_t FRAME_QUEUE_SIZE = 9;

struct Frame {
    GLuint frameTexture{};
    u32 width{};
    u32 height{};
    EGLSyncKHR renderFence{};
    EGLSyncKHR presentFence{};
};

class FrameQueue
{
public:
    FrameQueue();
    Frame* getRenderFrame();
    Frame* getPresentFrame(std::optional<std::chrono::time_point<std::chrono::steady_clock>> deadline);
    void validateRenderFrame(Frame* frame, int requiredWidth, int requiredHeight);
    void pushRenderedFrame(Frame* frame);
    void discardRenderedFrame(Frame* frame);
    void clear();

    // 120 fps mode: the frames are shown one after another, a display refresh each, instead of only
    // the newest one.
    void setSequential(bool enabled);
    // Whether the display is asking for frames fast enough to show 120 a second.
    bool isDisplayFast();

private:
    // Frames waiting beyond this are skipped in sequential mode, so that the picture never lags behind.
    static constexpr std::size_t MAX_SEQUENTIAL_BACKLOG = 3;

    void trackDisplayRate();

    bool sequential = false;
    std::chrono::time_point<std::chrono::steady_clock> displayWindowStart{};
    int displayRequests = 0;
    bool displayFast = false;
    std::mutex frameLock;
    std::condition_variable presentFrameReadyCondition;
    std::array<Frame, FRAME_QUEUE_SIZE> frames{};
    std::queue<Frame*> freeQueue{};
    std::deque<Frame*> presentQueue{};
    Frame* previousFrame = nullptr;
};

#endif //FRAMEQUEUE_H
