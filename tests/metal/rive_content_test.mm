// GPU test for VRORiveContent on the Metal driver. Draws the fixture that the
// host tests use and reads the texture back.
//
//   int runRiveContentTests(std::shared_ptr<VRODriverVisionOS> driver);
//
// returns the number of failed checks. No main: the macOS Metal test links it.
// Build with -fno-objc-arc, VRO_METAL=1, VIRO_WITH_RIVE=1 and
// VIRO_RIVE_FIXTURES set to the path of tests/rive/fixtures as a string
// literal. The flags of the sources under test are in docs/RIVE_APPLE.md.
//
// The fixture (tests/rive/fixtures/panel-content/scene.rml): artboard Main is
// 64x64 and has no background. A square of #0047FF is centred in it, 32 high,
// with opacity bound to the view model's `level` (0.5) and a width that grows
// from 16 to 48 over a one second loop. Artboard Second is 32x32 with a dot of
// #F4F1EA at its centre.

#include "VRORiveContent.h"

#include "VRODriverVisionOS.h"
#include "VROMaterial.h"
#include "VROMatrix4f.h"
#include "VROSurface.h"
#include "VROTexture.h"
#include "VROTextureSubstrateMetal.h"

#import <Metal/Metal.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#if __has_feature(objc_arc)
#error "rive_content_test.mm retains by hand; build it with -fno-objc-arc"
#endif

#ifndef VIRO_RIVE_FIXTURES
#error "define VIRO_RIVE_FIXTURES as the path of tests/rive/fixtures"
#endif

namespace {

int gFailures = 0;
int gChecks = 0;

bool expect(bool condition, const char *what) {
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::fprintf(stderr, "FAIL: rive content: %s\n", what);
    }
    return condition;
}

struct Pixel {
    int r, g, b, a;
};

struct Image {
    int width = 0, height = 0;
    size_t bytesPerRow = 0;
    std::vector<uint8_t> bytes;

    Pixel at(int x, int y) const {
        const uint8_t *p = &bytes[y * bytesPerRow + x * 4];
        return { p[0], p[1], p[2], p[3] };
    }
    int coveredPixels() const {
        int covered = 0;
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                if (at(x, y).a != 0) covered++;
            }
        }
        return covered;
    }
};

// Rive dithers by default, and blends at 8 bits.
const int kTolerance = 3;

bool expectPixel(const Image &image, int x, int y, Pixel want, const char *what) {
    if (image.bytes.empty()) {
        return expect(false, what);
    }
    const Pixel got = image.at(x, y);
    const bool ok = std::abs(got.r - want.r) <= kTolerance && std::abs(got.g - want.g) <= kTolerance &&
                    std::abs(got.b - want.b) <= kTolerance && std::abs(got.a - want.a) <= kTolerance;
    if (!expect(ok, what)) {
        std::fprintf(stderr, "      at %d,%d of %dx%d: got %d %d %d %d, want %d %d %d %d\n", x, y,
                     image.width, image.height, got.r, got.g, got.b, got.a,
                     want.r, want.g, want.b, want.a);
    }
    return ok;
}

const Pixel kClear = { 0, 0, 0, 0 };
// #0047FF premultiplied at opacity 0.5 and 1.
const Pixel kCobaltHalf = { 0, 36, 128, 128 };
const Pixel kCobalt = { 0, 71, 255, 255 };
// #F4F1EA premultiplied at opacity 0.5.
const Pixel kMineralHalf = { 122, 121, 117, 128 };

id <MTLTexture> sampledTexture(const std::shared_ptr<VROTexture> &texture,
                               std::shared_ptr<VRODriverVisionOS> metal) {
    std::shared_ptr<VRODriver> driver = metal;
    VROTextureSubstrateMetal *substrate =
        static_cast<VROTextureSubstrateMetal *>(texture->getSubstrate(0, driver, true));
    return substrate ? substrate->getTexture() : nil;
}

// Copies the texture the scene would sample. The copy leaves the bytes as they
// are stored, so sRGB views read back encoded. With no command buffer it makes
// one on the driver's queue; either way it is committed and waited for here.
Image readback(const std::shared_ptr<VROTexture> &texture, std::shared_ptr<VRODriverVisionOS> driver,
               id <MTLCommandBuffer> commandBuffer = nil) {
    Image image;
    id <MTLTexture> source = sampledTexture(texture, driver);
    if (!source) {
        return image;
    }
    image.width = (int) [source width];
    image.height = (int) [source height];
    image.bytesPerRow = (image.width * 4 + 255) / 256 * 256;
    const size_t length = image.bytesPerRow * image.height;

    id <MTLBuffer> buffer = [driver->getDevice() newBufferWithLength:length
                                                             options:MTLResourceStorageModeShared];
    if (!commandBuffer) {
        commandBuffer = [driver->getCommandQueue() commandBuffer];
    }
    id <MTLBlitCommandEncoder> blit = [commandBuffer blitCommandEncoder];
    [blit copyFromTexture:source
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(image.width, image.height, 1)
                 toBuffer:buffer
        destinationOffset:0
   destinationBytesPerRow:image.bytesPerRow
 destinationBytesPerImage:length];
    [blit endEncoding];
    [commandBuffer commit];
    [commandBuffer waitUntilCompleted];
    if ([commandBuffer status] == MTLCommandBufferStatusCompleted) {
        const uint8_t *bytes = (const uint8_t *) [buffer contents];
        image.bytes.assign(bytes, bytes + length);
    }
    [buffer release];
    return image;
}

std::vector<uint8_t> loadFixture() {
    std::ifstream in(std::string(VIRO_RIVE_FIXTURES) + "/panel-content.riv", std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

// Both animations loop, so the fixture never settles. loopValue is property 59
// (0x3B); 0 is oneShot. tests/rive/rive_panel_player_test.cpp checks this edit.
std::vector<uint8_t> oneShotFixture() {
    std::vector<uint8_t> bytes = loadFixture();
    for (size_t i = 0; i + 1 < bytes.size(); ++i) {
        if (bytes[i] == 0x3B && bytes[i + 1] == 0x01) bytes[i + 1] = 0x00;
    }
    return bytes;
}

// Updates until nothing more is wanted, reading back after each frame so that
// none of them finds the GPU busy.
bool settle(const std::shared_ptr<VRORiveContent> &content, std::shared_ptr<VRODriverVisionOS> driver) {
    for (int i = 0; i < 40 && content->needsFrame(); ++i) {
        content->update(0.1f);
        readback(content->getTexture(), driver);
    }
    return !content->needsFrame();
}

void testDrawsArtboard(std::shared_ptr<VRODriverVisionOS> driver, const std::vector<uint8_t> &riv) {
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 256, 256);
    if (!expect(content != nullptr, "create")) return;

    id <MTLTexture> sampled = sampledTexture(content->getTexture(), driver);
    expect([sampled pixelFormat] == MTLPixelFormatRGBA8Unorm_sRGB, "the scene samples an sRGB view");

    content->update(0);
    Image image = readback(content->getTexture(), driver);
    expect(!image.bytes.empty() && image.coveredPixels() == 0, "transparent before a file is loaded");

    // One frame on, the square is 16 of the artboard's 64 wide: 96..160 of 256.
    expect(content->loadFile(riv.data(), riv.size()), "loadFile accepted");
    content->update(0);
    image = readback(content->getTexture(), driver);
    expect(content->hasArtboard(), content->getLastError().c_str());
    expectPixel(image, 128, 128, kCobaltHalf, "the square, premultiplied and sRGB encoded");
    expectPixel(image, 80, 128, kClear, "transparent beside the square");
    expectPixel(image, 128, 32, kClear, "transparent above the square");
    expectPixel(image, 4, 4, kClear, "transparent in the corner");

    // Half a second later it is 32 wide: 64..192.
    for (int i = 0; i < 5; ++i) {
        content->update(0.1f);
        image = readback(content->getTexture(), driver);
    }
    expectPixel(image, 80, 128, kCobaltHalf, "the square has grown");
    expectPixel(image, 40, 128, kClear, "but not to the edge");
    expect(content->needsFrame(), "a looping animation keeps going");

    content->setNumber("level", 1.0f);
    content->update(0);
    image = readback(content->getTexture(), driver);
    expectPixel(image, 128, 128, kCobalt, "a view-model write changes the pixels");

    content->selectArtboard("Second");
    content->update(0);
    image = readback(content->getTexture(), driver);
    expectPixel(image, 128, 128, kMineralHalf, "another artboard");
    expectPixel(image, 4, 4, kClear, "transparent around the dot");

    const uint8_t garbage[] = { 'n', 'o' };
    content->loadFile(garbage, sizeof(garbage));
    content->update(0);
    expect(!content->getLastError().empty(), "a file that does not import is reported");
    image = readback(content->getTexture(), driver);
    expectPixel(image, 128, 128, kMineralHalf, "and leaves the content as it was");
}

void testSettledDrawsNothing(std::shared_ptr<VRODriverVisionOS> driver) {
    const std::vector<uint8_t> riv = oneShotFixture();
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 256, 256);
    if (!expect(content != nullptr, "create")) return;
    content->loadFile(riv.data(), riv.size());
    expect(settle(content, driver), "a one-shot animation settles");

    const uint64_t frames = content->getFrameCount();
    const Image before = readback(content->getTexture(), driver);
    expectPixel(before, 48, 128, kCobaltHalf, "settled at full width");
    for (int i = 0; i < 20; ++i) content->update(0.1f);
    expect(content->getFrameCount() == frames, "settled content draws no frames");
    expect(readback(content->getTexture(), driver).bytes == before.bytes, "and stays as it was");

    content->pointerDown(-10, -10);
    content->update(0.1f);
    expect(content->getFrameCount() == frames, "a press outside the texture draws no frame");
    content->pointerDown(128, 128);
    content->pointerUp(128, 128);
    content->update(0.1f);
    expect(content->getFrameCount() > frames, "a press inside reaches Rive");

    content->setNumber("level", 1.0f);
    settle(content, driver);
    expectPixel(readback(content->getTexture(), driver), 128, 128, kCobalt,
                "a write after settling is drawn");
}

void testResizeAndPause(std::shared_ptr<VRODriverVisionOS> driver, const std::vector<uint8_t> &riv) {
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 256, 256);
    if (!expect(content != nullptr, "create")) return;
    const std::shared_ptr<VROTexture> texture = content->getTexture();
    content->loadFile(riv.data(), riv.size());
    content->update(0);
    readback(texture, driver);

    content->setPaused(true);
    content->update(0.1f);
    const uint64_t frames = content->getFrameCount();
    content->update(0.1f);
    expect(content->getFrameCount() == frames, "paused content draws no frames");

    // 64x64 contained in 128x64: the artboard spans 32..96 at scale 1.
    content->resize(128, 64);
    content->setPaused(false);
    content->update(0);
    const Image image = readback(texture, driver);
    expect(content->getTexture() == texture, "the texture object survives a resize");
    expect(image.width == 128 && image.height == 64, "at the new size");
    expectPixel(image, 64, 32, kCobaltHalf, "the artboard is centred in it");
    expectPixel(image, 8, 32, kClear, "transparent beside the artboard");
}

void testBackgroundAndCorners(std::shared_ptr<VRODriverVisionOS> driver) {
    VRORiveContentOptions options;
    options.backgroundColor = 0xFFFF0000u;
    options.cornerRadiusPx = 64;
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 256, 256, options);
    if (!expect(content != nullptr, "create")) return;
    content->update(0);
    const Image image = readback(content->getTexture(), driver);
    expectPixel(image, 128, 128, { 255, 0, 0, 255 }, "background");
    expectPixel(image, 128, 4, { 255, 0, 0, 255 }, "background reaches the edge");
    expectPixel(image, 4, 4, kClear, "corners are clipped");
}

// The visionOS host encodes frames on a queue the driver does not own. The Rive
// frame has to be done before anything in that frame's command buffer reads it.
void testFrameQueueOrder(std::shared_ptr<VRODriverVisionOS> driver, const std::vector<uint8_t> &riv) {
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 1024, 1024);
    if (!expect(content != nullptr, "create")) return;
    content->loadFile(riv.data(), riv.size());

    id <MTLCommandQueue> queue = [driver->getDevice() newCommandQueue];
    bool ordered = true;
    for (int i = 0; i < 8; ++i) {
        const bool opaque = i % 2 == 1;
        id <MTLCommandBuffer> frame = [queue commandBuffer];
        driver->setFrameCommandBuffer(frame);
        content->setNumber("level", opaque ? 1.0f : 0.5f);
        content->update(0);
        const Image image = readback(content->getTexture(), driver, frame);
        driver->setFrameCommandBuffer(nil);
        ordered = expectPixel(image, 512, 512, opaque ? kCobalt : kCobaltHalf,
                              "a frame samples the Rive frame drawn for it") && ordered;
    }
    expect(ordered, "Rive frames are ordered on the frame's queue");
    content.reset();
    [queue release];
}

void testMaterialAndHits(std::shared_ptr<VRODriverVisionOS> driver) {
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 200, 100);
    if (!expect(content != nullptr, "create")) return;
    std::shared_ptr<VROSurface> surface = VROSurface::createSurface(2, 1);
    std::shared_ptr<VROMaterial> material = surface->getMaterials().front();
    content->applyTo(material);
    expect(material->getDiffuse().getTexture() == content->getTexture(), "diffuse texture");
    expect(material->getLightingModel() == VROLightingModel::Constant, "constant lighting");
    expect(material->getBlendMode() == VROBlendMode::PremultiplyAlpha, "premultiplied blending");
    expect(!material->needsToneMapping(), "no tone mapping");

    VROMatrix4f transform;
    transform.scale(2, 2, 2);
    transform.translate(5, 6, -7);
    float x = -1, y = -1;
    // The surface is 4x2 in the world, centred on 5, 6.
    expect(content->getPointerPosition(VROVector3f(5, 6, -7), transform, *surface, &x, &y) &&
               std::fabs(x - 100) < 0.01f && std::fabs(y - 50) < 0.01f, "hit at the centre");
    expect(content->getPointerPosition(VROVector3f(3, 7, -7), transform, *surface, &x, &y) &&
               std::fabs(x) < 0.01f && std::fabs(y) < 0.01f, "hit at the top left");
    expect(content->getPointerPosition(VROVector3f(7, 5, -7), transform, *surface, &x, &y) &&
               std::fabs(x - 200) < 0.01f && std::fabs(y - 100) < 0.01f, "hit at the bottom right");
    transform = VROMatrix4f();
    transform.scale(0, 0, 0);
    expect(!content->getPointerPosition(VROVector3f(0, 0, 0), transform, *surface, &x, &y),
           "a collapsed surface has no hit");
}

void testTeardown(std::shared_ptr<VRODriverVisionOS> driver, const std::vector<uint8_t> &riv) {
    std::shared_ptr<VRORiveContent> content = VRORiveContent::create(driver, 256, 256);
    if (!expect(content != nullptr, "create")) return;
    const std::shared_ptr<VROTexture> texture = content->getTexture();
    content->loadFile(riv.data(), riv.size());
    // Submitted and not waited for: dispose() has to.
    content->update(0);
    content->update(0.1f);
    content->dispose();
    content->dispose();
    expect(!content->loadFile(riv.data(), riv.size()), "calls after dispose are refused");
    content->update(0.1f);
    expect(!content->needsFrame(), "disposed content wants no frames");
    expectPixel(readback(texture, driver), 128, 128, kCobaltHalf,
                "the texture keeps the last frame after dispose");

    std::weak_ptr<VRORiveContent> weak = content;
    content.reset();
    expect(weak.expired(), "nothing else holds the content");
    expectPixel(readback(texture, driver), 128, 128, kCobaltHalf,
                "and after the content is gone");

    // Create and destroy with a frame in flight each time.
    for (int i = 0; i < 4; ++i) {
        content = VRORiveContent::create(driver, 64, 64);
        if (!expect(content != nullptr, "create again")) return;
        content->loadFile(riv.data(), riv.size());
        content->update(0);
        content.reset();
    }
}

} // namespace

int runRiveContentTests(std::shared_ptr<VRODriverVisionOS> driver) {
    gFailures = 0;
    gChecks = 0;
    @autoreleasepool {
        expect(VRORiveContent::isAvailable(), "this build links Rive");
        const std::vector<uint8_t> riv = loadFixture();
        expect(!riv.empty(), "fixture found in " VIRO_RIVE_FIXTURES);
        if (gFailures == 0) {
            testDrawsArtboard(driver, riv);
            testSettledDrawsNothing(driver);
            testResizeAndPause(driver, riv);
            testBackgroundAndCorners(driver);
            testFrameQueueOrder(driver, riv);
            testMaterialAndHits(driver);
            testTeardown(driver, riv);
        }
    }
    std::printf("rive content (Metal): %d of %d checks passed\n", gChecks - gFailures, gChecks);
    return gFailures;
}
