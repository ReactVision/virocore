//
//  VRORiveContent.cpp
//  ViroRenderer
//
//  The platform-neutral half of VRORiveContent: the call queue, when to advance
//  and draw, and error handling. The scene and the texture come from
//  VRORiveContentBackend. The material and hit mapping are in
//  VRORiveContentSurface.cpp. Plain C++11: the iOS target builds with gnu++11.
//

#include "VRORiveContent.h"
#include "VRORiveContentBackend.h"
#include "VROLog.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <mutex>
#include <vector>

#ifndef VIRO_WITH_RIVE
#define VIRO_WITH_RIVE 0
#endif

namespace {

const int kMaxDimension = 8192;
const size_t kMaxFileBytes = size_t(64) << 20;
const size_t kMaxNameLength = 1024;
const size_t kMaxStringValueLength = size_t(64) << 10;
// Bounds the queue when no frames are rendered.
const size_t kMaxQueuedCalls = 4096;
// A frame after a hitch advances at most this far, so animations do not jump.
const float kMaxFrameSeconds = 0.1f;
// Consecutive failed frames before waiting for the next change.
const int kMaxFailedFrames = 3;

bool validName(const std::string &name) { return name.size() <= kMaxNameLength; }
bool validPath(const std::string &path) { return !path.empty() && validName(path); }
bool validDimension(int value) { return value >= 1 && value <= kMaxDimension; }

VRORiveContentOptions sanitize(VRORiveContentOptions options) {
    const float radius = options.cornerRadiusPx;
    options.cornerRadiusPx = std::isfinite(radius) && radius > 0.0f ? radius : 0.0f;
    for (float *alignment : { &options.alignmentX, &options.alignmentY }) {
        *alignment = std::isfinite(*alignment) ? std::min(std::max(*alignment, -1.0f), 1.0f) : 0.0f;
    }
    const int fit = static_cast<int>(options.fit);
    if (fit < static_cast<int>(VRORiveFit::Fill) || fit > static_cast<int>(VRORiveFit::ScaleDown)) {
        options.fit = VRORiveFit::Contain;
    }
    return options;
}

} // namespace

struct VRORiveContent::Impl {
    typedef std::function<void(Impl &)> Call;

    // Any thread.
    mutable std::mutex queueMutex;
    std::vector<Call> queue;
    bool disposed = false;
    std::string lastError;

    // Written on the render thread, read anywhere.
    std::atomic<int> width;
    std::atomic<int> height;
    std::atomic<bool> loaded;
    std::atomic<bool> paused;
    std::atomic<bool> wantsFrame;
    std::atomic<uint64_t> frameCount;

    // Held by update() and dispose(), which may be on different threads. Never
    // taken with queueMutex held.
    std::mutex renderMutex;
    std::unique_ptr<VRORiveContentBackend> backend;
    std::string artboardName;
    std::string stateMachineName;
    // Settled until now: the next advance is by 0, not by the time spent idle.
    bool idle = true;
    float skippedSeconds = 0.0f;
    int failedFrames = 0;
    bool hasFrameTime = false;
    std::chrono::steady_clock::time_point lastFrameTime;

    // Set once by create().
    std::shared_ptr<VROTexture> texture;

    Impl(int widthPx, int heightPx) :
        width(widthPx), height(heightPx), loaded(false), paused(false),
        // The first frame clears the texture even when no file is loaded yet.
        wantsFrame(true), frameCount(0) {}

    bool enqueue(Call call) {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (disposed || queue.size() >= kMaxQueuedCalls) {
            return false;
        }
        queue.push_back(std::move(call));
        return true;
    }

    void report(const std::string &error) {
        pwarn("VRORiveContent: %s", error.c_str());
        std::lock_guard<std::mutex> lock(queueMutex);
        lastError = error;
    }

    void requestFrame() {
        wantsFrame = true;
        failedFrames = 0;
    }

    // Reports what a scene call left in error, and draws if it changed anything.
    void finish(const char *what, bool changed, const std::string &error) {
        if (!error.empty()) {
            report(std::string(what) + ": " + error);
        }
        if (changed) {
            requestFrame();
        }
    }

    void contentReplaced() {
        loaded = backend->getScene().hasArtboard();
        idle = true;
    }

    void frameFailed(const std::string &error) {
        report(error);
        // The failed frame may have been the last one wanted, so ask again.
        idle = true;
        if (++failedFrames < kMaxFailedFrames) {
            wantsFrame = true;
        } else {
            wantsFrame = false;
            report("gave up drawing until the content changes, after: " + error);
        }
    }

    void renderIfNeeded(float elapsedSeconds) {
        if (paused || !wantsFrame) {
            skippedSeconds = 0.0f;
            return;
        }
        if (!backend->canRender()) {
            // Try again next frame, without losing the time.
            skippedSeconds = std::min(skippedSeconds + elapsedSeconds, kMaxFrameSeconds);
            return;
        }
        const float seconds =
            idle ? 0.0f : std::min(elapsedSeconds + skippedSeconds, kMaxFrameSeconds);
        skippedSeconds = 0.0f;
        const bool more = backend->getScene().advance(seconds);
        std::string error;
        if (!backend->render(width, height, &error)) {
            frameFailed("render: " + error);
            return;
        }
        ++frameCount;
        idle = !more;
        wantsFrame = more;
    }
};

bool VRORiveContent::isAvailable() {
    return VIRO_WITH_RIVE != 0;
}

std::shared_ptr<VRORiveContent> VRORiveContent::create(std::shared_ptr<VRODriver> driver,
                                                       int widthPx, int heightPx,
                                                       VRORiveContentOptions options) {
#if VIRO_WITH_RIVE
    if (!driver) {
        pwarn("VRORiveContent: create called without a driver");
        return nullptr;
    }
    if (!validDimension(widthPx) || !validDimension(heightPx)) {
        pwarn("VRORiveContent: size %dx%d outside 1..%d", widthPx, heightPx, kMaxDimension);
        return nullptr;
    }
    std::string error;
    std::unique_ptr<VRORiveContentBackend> backend =
        VRORiveContentBackend::create(driver, widthPx, heightPx, sanitize(options), &error);
    if (!backend) {
        pwarn("VRORiveContent: %s", error.c_str());
        return nullptr;
    }
    std::unique_ptr<Impl> impl(new Impl(widthPx, heightPx));
    impl->backend = std::move(backend);
    impl->backend->getScene().setSize(widthPx, heightPx);
    impl->texture = impl->backend->getTexture();
    return std::shared_ptr<VRORiveContent>(new VRORiveContent(std::move(impl)));
#else
    (void) driver;
    (void) widthPx;
    (void) heightPx;
    (void) sanitize(options);
    pwarn("VRORiveContent: this build does not include Rive (VIRO_WITH_RIVE, docs/RIVE_APPLE.md)");
    return nullptr;
#endif
}

VRORiveContent::VRORiveContent(std::unique_ptr<Impl> impl) :
    _impl(std::move(impl)) {
}

VRORiveContent::~VRORiveContent() {
    dispose();
}

#pragma mark - Queued Calls

bool VRORiveContent::loadFile(const uint8_t *bytes, size_t length) {
    if (bytes == nullptr || length == 0 || length > kMaxFileBytes) {
        return false;
    }
    std::shared_ptr<std::vector<uint8_t>> file =
        std::make_shared<std::vector<uint8_t>>(bytes, bytes + length);
    return _impl->enqueue([file](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().load(file->data(), file->size(), impl.artboardName,
                                                      impl.stateMachineName, &error);
        if (ok) {
            impl.contentReplaced();
        }
        impl.finish("loadFile", ok, error);
    });
}

bool VRORiveContent::selectArtboard(const std::string &name) {
    if (!validName(name)) {
        return false;
    }
    return _impl->enqueue([name](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().selectArtboard(name, impl.stateMachineName, &error);
        if (ok) {
            impl.artboardName = name;
            impl.contentReplaced();
        }
        impl.finish("selectArtboard", ok, error);
    });
}

bool VRORiveContent::selectStateMachine(const std::string &name) {
    if (!validName(name)) {
        return false;
    }
    return _impl->enqueue([name](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().selectStateMachine(name, &error);
        if (ok) {
            impl.stateMachineName = name;
            impl.contentReplaced();
        }
        impl.finish("selectStateMachine", ok, error);
    });
}

bool VRORiveContent::setNumber(const std::string &path, float value) {
    if (!validPath(path)) {
        return false;
    }
    return _impl->enqueue([path, value](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().setNumber(path, value, &error);
        impl.finish("setNumber", ok, error);
    });
}

bool VRORiveContent::setBoolean(const std::string &path, bool value) {
    if (!validPath(path)) {
        return false;
    }
    return _impl->enqueue([path, value](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().setBoolean(path, value, &error);
        impl.finish("setBoolean", ok, error);
    });
}

bool VRORiveContent::setString(const std::string &path, const std::string &value) {
    if (!validPath(path) || value.size() > kMaxStringValueLength) {
        return false;
    }
    return _impl->enqueue([path, value](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().setString(path, value, &error);
        impl.finish("setString", ok, error);
    });
}

bool VRORiveContent::fireTrigger(const std::string &path) {
    if (!validPath(path)) {
        return false;
    }
    return _impl->enqueue([path](Impl &impl) {
        std::string error;
        const bool ok = impl.backend->getScene().fireTrigger(path, &error);
        impl.finish("fireTrigger", ok, error);
    });
}

bool VRORiveContent::pointerDown(float xPx, float yPx, int pointerId) {
    if (!std::isfinite(xPx) || !std::isfinite(yPx)) {
        return false;
    }
    return _impl->enqueue([xPx, yPx, pointerId](Impl &impl) {
        if (impl.backend->getScene().pointer(VRORivePointerEvent::Down, xPx, yPx, pointerId)) {
            impl.requestFrame();
        }
    });
}

bool VRORiveContent::pointerMove(float xPx, float yPx, int pointerId) {
    if (!std::isfinite(xPx) || !std::isfinite(yPx)) {
        return false;
    }
    return _impl->enqueue([xPx, yPx, pointerId](Impl &impl) {
        if (impl.backend->getScene().pointer(VRORivePointerEvent::Move, xPx, yPx, pointerId)) {
            impl.requestFrame();
        }
    });
}

bool VRORiveContent::pointerUp(float xPx, float yPx, int pointerId) {
    if (!std::isfinite(xPx) || !std::isfinite(yPx)) {
        return false;
    }
    return _impl->enqueue([xPx, yPx, pointerId](Impl &impl) {
        if (impl.backend->getScene().pointer(VRORivePointerEvent::Up, xPx, yPx, pointerId)) {
            impl.requestFrame();
        }
    });
}

bool VRORiveContent::setPaused(bool paused) {
    return _impl->enqueue([paused](Impl &impl) {
        impl.paused = paused;
        if (!paused) {
            impl.idle = true;
            impl.requestFrame();
        }
    });
}

bool VRORiveContent::resize(int widthPx, int heightPx) {
    if (!validDimension(widthPx) || !validDimension(heightPx)) {
        return false;
    }
    return _impl->enqueue([widthPx, heightPx](Impl &impl) {
        if (impl.width == widthPx && impl.height == heightPx) {
            return;
        }
        impl.width = widthPx;
        impl.height = heightPx;
        impl.backend->getScene().setSize(widthPx, heightPx);
        impl.requestFrame();
    });
}

#pragma mark - State

std::shared_ptr<VROTexture> VRORiveContent::getTexture() const {
    return _impl->texture;
}

int VRORiveContent::getWidth() const {
    return _impl->width;
}

int VRORiveContent::getHeight() const {
    return _impl->height;
}

bool VRORiveContent::hasArtboard() const {
    return _impl->loaded;
}

bool VRORiveContent::needsFrame() const {
    std::lock_guard<std::mutex> lock(_impl->queueMutex);
    return !_impl->disposed &&
           (!_impl->queue.empty() || (_impl->wantsFrame && !_impl->paused));
}

uint64_t VRORiveContent::getFrameCount() const {
    return _impl->frameCount;
}

std::string VRORiveContent::getLastError() const {
    std::lock_guard<std::mutex> lock(_impl->queueMutex);
    return _impl->lastError;
}

#pragma mark - Render Thread

void VRORiveContent::update(float elapsedSeconds) {
    std::lock_guard<std::mutex> renderLock(_impl->renderMutex);
    if (!_impl->backend) {
        return;
    }
    std::string error;
    switch (_impl->backend->beginFrame(&error)) {
        case VRORiveContentBackend::FrameStatus::None:
            break;
        case VRORiveContentBackend::FrameStatus::Completed:
            _impl->failedFrames = 0;
            break;
        case VRORiveContentBackend::FrameStatus::Failed:
            _impl->frameFailed("GPU: " + error);
            break;
    }

    std::vector<Impl::Call> calls;
    {
        std::lock_guard<std::mutex> lock(_impl->queueMutex);
        calls.swap(_impl->queue);
    }
    for (Impl::Call &call : calls) {
        call(*_impl);
    }
    _impl->renderIfNeeded(elapsedSeconds > 0.0f ? elapsedSeconds : 0.0f);
}

void VRORiveContent::onFrameWillRender(const VRORenderContext &context) {
    (void) context;
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const float elapsed = _impl->hasFrameTime
        ? std::chrono::duration<float>(now - _impl->lastFrameTime).count() : 0.0f;
    _impl->hasFrameTime = true;
    _impl->lastFrameTime = now;
    update(elapsed);
}

void VRORiveContent::onFrameDidRender(const VRORenderContext &context) {
    (void) context;
}

void VRORiveContent::dispose() {
    std::lock_guard<std::mutex> renderLock(_impl->renderMutex);
    {
        std::lock_guard<std::mutex> lock(_impl->queueMutex);
        _impl->disposed = true;
        _impl->queue.clear();
    }
    _impl->backend.reset();
    _impl->loaded = false;
}
