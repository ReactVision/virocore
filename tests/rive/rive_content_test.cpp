// Host test for VRORiveContent's platform-neutral half: the call queue, when a
// frame is drawn, failure handling and dispose(). Builds the real
// VRORiveContent.cpp with VIRO_WITH_RIVE=1 against a fake backend and scene, so
// it needs no Metal, GL or rive. Run by scripts/test-rive-content.sh under
// ThreadSanitizer.

#include "VRORiveContent.h"
#include "VRORiveContentBackend.h"

#include <android/log.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

int __android_log_print(int, const char *, const char *, ...) { return 0; }

class VROTexture {};
class VRODriver {};

namespace {

int gFailures = 0;
int gChecks = 0;

void expect(bool condition, const char *what) {
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

// What the fakes saw and how they should answer. Reset per test.
struct Fake {
    std::string log;
    std::vector<float> advances;
    int moving = 0;           // advance() returns true this many more times
    bool canRender = true;
    bool renderFails = false;
    bool gpuFails = false;    // the next beginFrame() after a frame reports it
    bool framePending = false;
    int renders = 0;
    int width = 0, height = 0;
    bool alive = false;
    bool artboard = false;
};
Fake gFake;

class FakeScene : public VRORiveScene {
public:
    void setSize(int, int) override { gFake.log += "z"; }
    bool load(const uint8_t *bytes, size_t, const std::string &artboard, const std::string &machine,
              std::string *error) override {
        gFake.log += "L(" + artboard + "," + machine + ")";
        if (bytes[0] != 'R') {
            *error = "malformed";
            return false;
        }
        gFake.artboard = true;
        return true;
    }
    bool selectArtboard(const std::string &artboard, const std::string &machine,
                        std::string *error) override {
        gFake.log += "A(" + artboard + "," + machine + ")";
        if (artboard == "missing") {
            *error = "no artboard";
            return false;
        }
        return true;
    }
    bool selectStateMachine(const std::string &machine, std::string *) override {
        gFake.log += "S(" + machine + ")";
        return true;
    }
    bool hasArtboard() const override { return gFake.artboard; }
    bool setNumber(const std::string &path, float, std::string *error) override {
        gFake.log += "n";
        if (path == "missing") {
            *error = "no property";
            return false;
        }
        return true;
    }
    bool setBoolean(const std::string &, bool, std::string *) override { return true; }
    bool setString(const std::string &, const std::string &, std::string *) override { return true; }
    bool fireTrigger(const std::string &, std::string *) override { return true; }
    bool pointer(VRORivePointerEvent event, float x, float, int) override {
        gFake.log += event == VRORivePointerEvent::Down ? "D"
                     : event == VRORivePointerEvent::Move ? "M" : "U";
        return x >= 0.0f; // Outside the shape: dropped.
    }
    bool advance(float seconds) override {
        gFake.log += "a";
        gFake.advances.push_back(seconds);
        if (gFake.moving <= 0) return false;
        --gFake.moving;
        return true;
    }
};

class FakeBackend : public VRORiveContentBackend {
public:
    FakeBackend() : _texture(std::make_shared<VROTexture>()) { gFake.alive = true; }
    ~FakeBackend() override { gFake.alive = false; }
    VRORiveScene &getScene() override { return _scene; }
    std::shared_ptr<VROTexture> getTexture() override { return _texture; }
    FrameStatus beginFrame(std::string *error) override {
        if (!gFake.framePending) return FrameStatus::None;
        gFake.framePending = false;
        if (gFake.gpuFails) {
            *error = "lost";
            return FrameStatus::Failed;
        }
        return FrameStatus::Completed;
    }
    bool canRender() override { return gFake.canRender; }
    bool render(int width, int height, std::string *error) override {
        gFake.log += "r";
        if (gFake.renderFails) {
            *error = "no";
            return false;
        }
        gFake.width = width;
        gFake.height = height;
        ++gFake.renders;
        gFake.framePending = true;
        return true;
    }

private:
    FakeScene _scene;
    std::shared_ptr<VROTexture> _texture;
};

const uint8_t kGood[] = {'R', 'I', 'V', 'E'};
const uint8_t kBad[] = {'n', 'o'};
const float kFrame = 1.0f / 60.0f;

std::shared_ptr<VRORiveContent> make() {
    gFake = Fake();
    return VRORiveContent::create(std::make_shared<VRODriver>(), 64, 32);
}

void testCreate() {
    expect(VRORiveContent::isAvailable(), "available with VIRO_WITH_RIVE=1");
    expect(VRORiveContent::create(nullptr, 64, 64) == nullptr, "null driver refused");
    expect(VRORiveContent::create(std::make_shared<VRODriver>(), 0, 64) == nullptr,
           "zero width refused");
    expect(VRORiveContent::create(std::make_shared<VRODriver>(), 64, 8193) == nullptr,
           "oversize refused");
    std::shared_ptr<VRORiveContent> content = make();
    expect(content && content->getTexture(), "content has a texture from the start");
    expect(content->needsFrame(), "the first frame is wanted, to clear the texture");
}

void testSettledDrawsNothing() {
    std::shared_ptr<VRORiveContent> content = make();
    expect(content->loadFile(kGood, sizeof(kGood)), "load queued");
    expect(!content->hasArtboard(), "nothing loads before a frame");
    gFake.moving = 3;
    for (int i = 0; i < 20; ++i) content->update(kFrame);
    expect(content->hasArtboard(), "file loaded");
    expect(gFake.renders == 4 && content->getFrameCount() == 4,
           "three moving frames and the settled one are drawn, then none");
    expect(!content->needsFrame(), "settled");
    expect(gFake.advances[0] == 0.0f, "first advance is by zero");
    expect(gFake.advances[1] == kFrame, "then by the frame time");

    expect(content->setNumber("level", 1.0f), "write queued");
    expect(content->needsFrame(), "a queued write wants a frame");
    content->update(5.0f);
    expect(gFake.renders == 5, "one frame for a write");
    expect(gFake.advances.back() == 0.0f, "idle time is not advanced");
}

void testBatchAndOrder() {
    std::shared_ptr<VRORiveContent> content = make();
    content->selectArtboard("Main");
    content->selectStateMachine("Spin");
    content->loadFile(kGood, sizeof(kGood));
    content->setNumber("level", 1.0f);
    content->pointerDown(1.0f, 1.0f);
    content->pointerUp(1.0f, 1.0f);
    gFake.log.clear();
    content->update(kFrame);
    expect(gFake.log == "A(Main,)S(Spin)L(Main,Spin)nDUar",
           "calls are applied in order before one advance and one frame");
}

void testFailedCalls() {
    std::shared_ptr<VRORiveContent> content = make();
    content->update(kFrame);
    expect(!content->loadFile(nullptr, 4) && !content->loadFile(kGood, 0), "empty file refused");
    expect(!content->setNumber("", 1.0f), "empty path refused");
    expect(!content->pointerDown(NAN, 0.0f), "non-finite pointer refused");
    expect(!content->resize(0, 4), "empty size refused");
    const int renders = gFake.renders;
    content->loadFile(kBad, sizeof(kBad));
    content->update(kFrame);
    expect(content->getLastError() == "loadFile: malformed", "a bad file is reported");
    expect(gFake.renders == renders, "a bad file draws nothing");
    content->selectArtboard("missing");
    content->loadFile(kGood, sizeof(kGood));
    gFake.log.clear();
    content->update(kFrame);
    expect(gFake.log.find("L(,)") != std::string::npos, "a refused artboard name is not kept");
    const int before = gFake.renders;
    content->setNumber("missing", 1.0f);
    content->pointerDown(-1.0f, 0.0f);
    content->update(kFrame);
    expect(gFake.renders == before, "calls that change nothing draw nothing");
}

void testBusyKeepsTime() {
    std::shared_ptr<VRORiveContent> content = make();
    gFake.moving = 100;
    content->update(kFrame);
    gFake.canRender = false;
    content->update(kFrame);
    content->update(kFrame);
    expect(gFake.renders == 1 && gFake.advances.size() == 1, "nothing advances while busy");
    gFake.canRender = true;
    content->update(kFrame);
    expect(gFake.advances.back() > 2.9f * kFrame && gFake.advances.back() < 3.1f * kFrame,
           "skipped time is made up");
    content->update(9.0f);
    expect(gFake.advances.back() == 0.1f, "a hitch advances at most 0.1 s");
    content->update(-1.0f);
    expect(gFake.advances.back() == 0.0f, "negative time is ignored");
}

void testPauseAndResize() {
    std::shared_ptr<VRORiveContent> content = make();
    gFake.moving = 100;
    content->update(kFrame);
    content->setPaused(true);
    content->update(kFrame);
    content->update(kFrame);
    expect(gFake.renders == 1 && !content->needsFrame(), "paused content draws nothing");
    content->resize(128, 16);
    content->update(kFrame);
    expect(content->getWidth() == 128 && content->getHeight() == 16, "resize applied while paused");
    expect(gFake.renders == 1, "still paused");
    content->setPaused(false);
    content->update(kFrame);
    expect(gFake.renders == 2 && gFake.width == 128 && gFake.height == 16,
           "resumed at the new size");
    expect(gFake.advances.back() == 0.0f, "paused time is not advanced");
}

void testGpuFailures() {
    std::shared_ptr<VRORiveContent> content = make();
    content->update(kFrame);
    gFake.gpuFails = true;
    for (int i = 0; i < 10; ++i) content->update(kFrame);
    expect(gFake.renders == 3, "a failing GPU is retried, then left alone");
    expect(!content->needsFrame(), "gave up");
    expect(content->getLastError().find("lost") != std::string::npos, "and said why");
    gFake.gpuFails = false;
    content->setNumber("level", 1.0f);
    content->update(kFrame);
    content->update(kFrame);
    expect(gFake.renders == 4, "a change draws again");

    content = make();
    gFake.renderFails = true;
    for (int i = 0; i < 10; ++i) content->update(kFrame);
    expect(gFake.log == "zararar", "a failing submit is tried three times");
    expect(content->getFrameCount() == 0, "failed submits are not counted");
}

void testDispose() {
    std::shared_ptr<VRORiveContent> content = make();
    std::shared_ptr<VROTexture> texture = content->getTexture();
    content->loadFile(kGood, sizeof(kGood));
    content->update(kFrame);
    content->dispose();
    expect(!gFake.alive, "backend released");
    expect(content->getTexture() == texture, "the texture stays");
    expect(!content->loadFile(kGood, sizeof(kGood)) && !content->setPaused(true) &&
               !content->pointerDown(0.0f, 0.0f),
           "calls after dispose are refused");
    expect(!content->needsFrame() && !content->hasArtboard(), "disposed content wants nothing");
    content->update(kFrame);
    content->dispose();

    content = make();
    content.reset();
    expect(!gFake.alive, "the destructor disposes");
}

void testQueueIsBounded() {
    std::shared_ptr<VRORiveContent> content = make();
    int accepted = 0;
    while (accepted < 10000 && content->pointerMove(1.0f, 1.0f)) ++accepted;
    expect(accepted == 4096, "calls are refused once 4096 wait");
    content->update(kFrame);
    expect(content->pointerMove(1.0f, 1.0f), "and accepted again after a frame");
}

// One thread renders, one feeds input, and the content is disposed under both.
void testThreads() {
    std::shared_ptr<VRORiveContent> content = make();
    gFake.moving = 1000000;
    std::atomic<bool> stop(false);
    std::thread render([&] {
        while (!stop) content->update(kFrame);
    });
    std::thread input([&] {
        while (!stop) {
            content->setNumber("level", 0.5f);
            content->pointerMove(2.0f, 2.0f);
            content->needsFrame();
            content->getLastError();
            content->getWidth();
        }
    });
    while (content->getFrameCount() < 200) std::this_thread::yield();
    content->dispose();
    const uint64_t frames = content->getFrameCount();
    std::this_thread::yield();
    expect(content->getFrameCount() == frames, "no frame after dispose");
    stop = true;
    render.join();
    input.join();
}

} // namespace

std::unique_ptr<VRORiveContentBackend> VRORiveContentBackend::create(
    std::shared_ptr<VRODriver>, int, int, const VRORiveContentOptions &, std::string *) {
    return std::unique_ptr<VRORiveContentBackend>(new FakeBackend());
}

int main() {
    testCreate();
    testSettledDrawsNothing();
    testBatchAndOrder();
    testFailedCalls();
    testBusyKeepsTime();
    testPauseAndResize();
    testGpuFailures();
    testDispose();
    testQueueIsBounded();
    testThreads();
    if (gFailures != 0) {
        std::fprintf(stderr, "rive content: %d of %d checks failed\n", gFailures, gChecks);
        return 1;
    }
    std::printf("rive content: %d checks passed\n", gChecks);
    return 0;
}
