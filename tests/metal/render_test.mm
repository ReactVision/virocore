// Tests of the Metal driver: scenes drawn by VRORenderer into a texture that is read back.
//
// The camera is at the origin and looks along -z with a 90 degree field of view, so at
// distance d the view covers -d to d in x and y. Pixels are addressed the same way, from -1
// to 1 with y up. Colours are read as sRGB bytes; 0 and 255 are the same in linear light.

#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "VROBox.h"
#include "VROChoreographer.h"
#include "VROData.h"
#include "VRODriverVisionOS.h"
#include "VROEye.h"
#include "VROInputControllerBase.h"
#include "VROInputPresenter.h"
#include "VROLight.h"
#include "VROMaterial.h"
#include "VRONode.h"
#include "VROPlatformUtil.h"
#include "VROPolyline.h"
#include "VROPortal.h"
#include "VROPortalFrame.h"
#include "VROPostProcessEffectFactory.h"
#include "VRORenderer.h"
#include "VROScene.h"
#include "VROSceneController.h"
#include "VROShaderModifier.h"
#include "VROSphere.h"
#include "VROSurface.h"
#include "VROText.h"
#include "VROTexture.h"
#include "VROTypeface.h"

namespace {

int gFailures = 0;
int gChecks = 0;
std::string gTest;

void expect(bool condition, const std::string &what) {
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::printf("FAIL %s: %s\n", gTest.c_str(), what.c_str());
    }
}

struct Color {
    int r, g, b, a;

    std::string string() const {
        return "(" + std::to_string(r) + " " + std::to_string(g) + " " + std::to_string(b) + " " +
               std::to_string(a) + ")";
    }
    int brightness() const { return r + g + b; }
};

const Color kBlack = { 0, 0, 0, 255 };
const Color kWhite = { 255, 255, 255, 255 };
const Color kRed   = { 255, 0, 0, 255 };
const Color kGreen = { 0, 255, 0, 255 };
const Color kBlue  = { 0, 0, 255, 255 };

void expectColor(Color actual, Color wanted, const std::string &what, int tolerance = 6) {
    const bool close = std::abs(actual.r - wanted.r) <= tolerance && std::abs(actual.g - wanted.g) <= tolerance &&
                       std::abs(actual.b - wanted.b) <= tolerance;
    expect(close, what + ": got " + actual.string() + ", wanted " + wanted.string());
}

struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> bgra;

    Color at(float x, float y) const {
        const int column = std::min(width - 1,  std::max(0, (int)((x + 1) * 0.5f * width)));
        const int row    = std::min(height - 1, std::max(0, (int)((1 - y) * 0.5f * height)));
        const uint8_t *pixel = &bgra[(row * width + column) * 4];
        return { pixel[2], pixel[1], pixel[0], pixel[3] };
    }
    long brightness() const {
        long total = 0;
        for (size_t i = 0; i < bgra.size(); i += 4) {
            total += bgra[i] + bgra[i + 1] + bgra[i + 2];
        }
        return total;
    }
};

class NoInput : public VROInputControllerBase {
public:
    explicit NoInput(std::shared_ptr<VRODriver> driver) : VROInputControllerBase(driver) {}
    std::string getHeadset() override { return "test"; }
    std::string getController() override { return "test"; }
    VROVector3f getDragForwardOffset() override { return {}; }

protected:
    std::shared_ptr<VROInputPresenter> createPresenter(std::shared_ptr<VRODriver> driver) override {
        return std::make_shared<VROInputPresenter>();
    }
};

VRORendererConfiguration plain() {
    VRORendererConfiguration config;
    config.enableShadows = false;
    config.enableBloom = false;
    config.enableHDR = false;
    config.enablePBR = false;
    return config;
}

VRORendererConfiguration hdr() {
    VRORendererConfiguration config = plain();
    config.enableHDR = true;
    return config;
}

// A scene, and the renderer that draws it as the visionOS host does.
class Stage {
public:
    static const int kSize = 256;

    std::shared_ptr<VRODriverVisionOS> metal;
    std::shared_ptr<VRODriver> driver;
    std::shared_ptr<VRORenderer> renderer;
    std::shared_ptr<VROSceneController> controller = std::make_shared<VROSceneController>();
    // Called while the display pass is open, after the scene.
    std::function<void(const VRORenderContext &)> afterScene;

    Stage(std::shared_ptr<VRODriverVisionOS> driver, VRORendererConfiguration config = plain()) :
        metal(driver), driver(driver), _input(std::make_shared<NoInput>(driver)) {
        renderer = std::make_shared<VRORenderer>(config, _input);
        renderer->setSceneController(controller, this->driver);
        setClearColor({ 0, 0, 0, 1 });

        _color = newTexture(MTLPixelFormatBGRA8Unorm_sRGB);
        // The driver adds a stencil buffer to a drawable that has none, on Apple GPUs. Others
        // take depth and stencil only from one texture.
        _depth = newTexture([metal->getDevice() supportsFamily:MTLGPUFamilyApple1]
                                ? MTLPixelFormatDepth32Float : MTLPixelFormatDepth32Float_Stencil8);
    }
    ~Stage() {
        renderer.reset();
        controller.reset();
        VROPlatformDrainRendererQueue();
        [_color release];
        [_depth release];
    }

    std::shared_ptr<VROPortal> root() { return controller->getScene()->getRootNode(); }

    void setClearColor(VROVector4f color) {
        _clear = color;
        renderer->setClearColor(color, driver);
    }

    std::shared_ptr<VRONode> add(std::shared_ptr<VROGeometry> geometry, VROVector3f position,
                                 std::shared_ptr<VRONode> parent = nullptr) {
        std::shared_ptr<VRONode> node = std::make_shared<VRONode>();
        node->setGeometry(geometry);
        node->setPosition(position);
        (parent ? parent : std::static_pointer_cast<VRONode>(root()))->addChildNode(node);
        return node;
    }

    // Several frames, since visibility fades in and preprocesses run one step a frame.
    Image draw(int frames = 3) {
        Image image;
        for (int i = 0; i < frames; i++) {
            image = drawFrame();
        }
        return image;
    }

private:
    std::shared_ptr<NoInput> _input;
    id <MTLTexture> _color = nil;
    id <MTLTexture> _depth = nil;
    VROVector4f _clear;
    int _frame = 0;

    id <MTLTexture> newTexture(MTLPixelFormat format) {
        MTLTextureDescriptor *descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:kSize height:kSize mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor.storageMode = MTLStorageModePrivate;
        return [metal->getDevice() newTextureWithDescriptor:descriptor];
    }

    Image drawFrame() {
        @autoreleasepool {
            VROPlatformDrainRendererQueue();
            const float near = 0.01f, far = 50.0f;
            // 90 degrees both ways, into Metal's 0 to 1 depth.
            float elements[16] = { 1, 0, 0, 0,   0, 1, 0, 0,   0, 0, far / (near - far), -1,
                                   0, 0, near * far / (near - far), 0 };
            const VROMatrix4f projection(elements);
            const VROViewport viewport(0, 0, kSize, kSize);

            id <MTLCommandBuffer> commandBuffer = [metal->getCommandQueue() commandBuffer];
            metal->setFrameCommandBuffer(commandBuffer);
            renderer->prepareFrame(_frame, viewport, VROFieldOfView(45, 45, 45, 45), VROMatrix4f(), projection, driver);

            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture     = _color;
            pass.colorAttachments[0].loadAction  = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor  = MTLClearColorMake(_clear.x, _clear.y, _clear.z, _clear.w);
            pass.depthAttachment.texture     = _depth;
            pass.depthAttachment.loadAction  = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth  = 1.0;
            metal->beginDisplayPass(pass);
            renderer->renderEye(VROEyeType::Monocular, VROMatrix4f(), projection, viewport, driver);
            if (afterScene) {
                afterScene(*renderer->getRenderContext());
            }
            metal->endDisplayPass();
            renderer->endFrame(driver);
            ++_frame;

            const NSUInteger bytesPerRow = kSize * 4;
            id <MTLBuffer> buffer = [metal->getDevice() newBufferWithLength:bytesPerRow * kSize
                                                                    options:MTLResourceStorageModeShared];
            id <MTLBlitCommandEncoder> blit = [commandBuffer blitCommandEncoder];
            [blit copyFromTexture:_color sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSize, kSize, 1)
                         toBuffer:buffer destinationOffset:0
           destinationBytesPerRow:bytesPerRow destinationBytesPerImage:bytesPerRow * kSize];
            [blit endEncoding];
            [commandBuffer commit];
            [commandBuffer waitUntilCompleted];
            metal->setFrameCommandBuffer(nil);
            expect(commandBuffer.status == MTLCommandBufferStatusCompleted,
                   std::string("the GPU completed the frame ") +
                   (commandBuffer.error ? commandBuffer.error.localizedDescription.UTF8String : ""));

            Image image;
            image.width = image.height = kSize;
            const uint8_t *bytes = (const uint8_t *)buffer.contents;
            image.bgra.assign(bytes, bytes + bytesPerRow * kSize);
            [buffer release];
            return image;
        }
    }
};

typedef std::array<uint8_t, 4> Texel;
const Texel kTexelRed   = {{ 255, 0, 0, 255 }};
const Texel kTexelGreen = {{ 0, 255, 0, 255 }};
const Texel kTexelBlue  = {{ 0, 0, 255, 255 }};
const Texel kTexelWhite = {{ 255, 255, 255, 255 }};

std::shared_ptr<VROData> solidData(int size, Texel texel) {
    std::vector<uint8_t> bytes;
    for (int i = 0; i < size * size; i++) {
        bytes.insert(bytes.end(), texel.begin(), texel.end());
    }
    return std::make_shared<VROData>((const void *)bytes.data(), (int)bytes.size());
}

std::shared_ptr<VROTexture> texture2D(int width, int height, const std::vector<Texel> &texels) {
    std::vector<uint8_t> bytes;
    for (const Texel &texel : texels) {
        bytes.insert(bytes.end(), texel.begin(), texel.end());
    }
    std::vector<std::shared_ptr<VROData>> data = {
        std::make_shared<VROData>((const void *)bytes.data(), (int)bytes.size())
    };
    std::shared_ptr<VROTexture> texture = std::make_shared<VROTexture>(
        VROTextureType::Texture2D, VROTextureFormat::RGBA8, VROTextureInternalFormat::RGBA8, true,
        VROMipmapMode::None, data, width, height, std::vector<uint32_t>());
    texture->setMinificationFilter(VROFilterMode::Nearest);
    texture->setMagnificationFilter(VROFilterMode::Nearest);
    return texture;
}

// A surface facing the camera that takes no light. Tone mapping would change its colour.
std::shared_ptr<VROSurface> quad(float width, float height, VROVector4f color) {
    std::shared_ptr<VROSurface> surface = VROSurface::createSurface(width, height);
    const std::shared_ptr<VROMaterial> &material = surface->getMaterials().front();
    material->setLightingModel(VROLightingModel::Constant);
    material->getDiffuse().setColor(color);
    material->setNeedsToneMapping(false);
    return surface;
}

const VROVector4f kColorWhite = { 1, 1, 1, 1 };
const VROVector4f kColorRed   = { 1, 0, 0, 1 };
const VROVector4f kColorGreen = { 0, 1, 0, 1 };
const VROVector4f kColorBlue  = { 0, 0, 1, 1 };

#pragma mark - Drawing

void testConstantColor(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    stage.setClearColor({ 0, 0, 1, 1 });
    stage.add(quad(2, 2, kColorRed), { 0, 0, -2 });
    const Image image = stage.draw();
    expectColor(image.at(0, 0), kRed, "surface");
    expectColor(image.at(0.45f, -0.45f), kRed, "surface near its corner");
    expectColor(image.at(0.6f, 0), kBlue, "clear colour beside it");
}

void testColorsAreSRGB(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    stage.add(quad(1, 1, { 0.5f, 0.5f, 0.5f, 1 }), { -1, 0, -2 });
    std::shared_ptr<VROSurface> lit = quad(1, 1, kColorWhite);
    lit->getMaterials().front()->setLightingModel(VROLightingModel::Lambert);
    stage.add(lit, { 1, 0, -2 });
    std::shared_ptr<VROLight> ambient = std::make_shared<VROLight>(VROLightType::Ambient);
    ambient->setColor({ 1, 1, 1 });
    ambient->setIntensity(500);
    stage.root()->addLight(ambient);
    const Image image = stage.draw();
    expectColor(image.at(-0.5f, 0), { 128, 128, 128, 255 }, "material colour 0.5");
    expectColor(image.at(0.5f, 0), { 188, 188, 188, 255 }, "white under half of an ambient light");
}

void testConstantIgnoresAmbientLight(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    surface->getMaterials().front()->getDiffuse().setTexture(texture2D(1, 1, { {{ 128, 128, 128, 255 }} }));
    stage.add(surface, { 0, 0, -2 });
    std::shared_ptr<VROLight> ambient = std::make_shared<VROLight>(VROLightType::Ambient);
    ambient->setColor({ 1, 1, 1 });
    ambient->setIntensity(1000);
    stage.root()->addLight(ambient);
    expectColor(stage.draw().at(0, 0), { 128, 128, 128, 255 }, "texture under an ambient light");
}

void testDepth(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> far = quad(6, 6, kColorRed);
    stage.add(quad(2, 2, kColorGreen), { 0, 0, -2 });
    std::shared_ptr<VRONode> farNode = stage.add(far, { 0, 0, -3 });
    // Without this, surfaces draw from back to front.
    farNode->setRenderingOrder(10);
    Image image = stage.draw();
    expectColor(image.at(0, 0), kGreen, "near surface hides the far one drawn after it");
    expectColor(image.at(0.8f, 0), kRed, "far surface");

    far->getMaterials().front()->setReadsFromDepthBuffer(false);
    expectColor(stage.draw().at(0, 0), kRed, "surface that does not test depth");

    // Drawn first and without depth, so it hides nothing.
    far->getMaterials().front()->setReadsFromDepthBuffer(true);
    farNode->setRenderingOrder(-10);
    far->getMaterials().front()->setWritesToDepthBuffer(false);
    std::shared_ptr<VROSurface> behind = quad(12, 12, kColorBlue);
    stage.add(behind, { 0, 0, -4 });
    expectColor(stage.draw().at(0.8f, 0), kBlue, "surface behind one that writes no depth");
}

void testColorWriteMask(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    surface->getMaterials().front()->setColorWriteMask(VROColorMaskRed);
    stage.add(surface, { 0, 0, -2 });
    expectColor(stage.draw().at(0, 0), kRed, "white through a red mask");
}

void testCulling(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    std::shared_ptr<VRONode> node = stage.add(surface, { 0, 0, -2 });
    node->setRotationEulerY(M_PI);
    surface->getMaterials().front()->setCullMode(VROCullMode::Back);
    expectColor(stage.draw().at(0, 0), kBlack, "back face culled");
    surface->getMaterials().front()->setCullMode(VROCullMode::Front);
    expectColor(stage.draw().at(0, 0), kWhite, "back face with front faces culled");
    surface->getMaterials().front()->setCullMode(VROCullMode::None);
    expectColor(stage.draw().at(0, 0), kWhite, "back face without culling");
}

void testBlending(std::shared_ptr<VRODriverVisionOS> driver) {
    struct Case { const char *name; VROBlendMode mode; VROVector4f color; Color wanted; };
    // Over green. Half of a colour in linear light reads as 188.
    const Case cases[] = {
        { "none",     VROBlendMode::None,     { 1, 0, 0, 0.5f }, { 255, 0, 0, 255 } },
        { "alpha",    VROBlendMode::Alpha,    { 1, 0, 0, 0.5f }, { 188, 188, 0, 255 } },
        { "add",      VROBlendMode::Add,      { 1, 0, 0, 1 },    { 255, 255, 0, 255 } },
        { "multiply", VROBlendMode::Multiply, { 1, 0.5f, 1, 1 }, { 0, 128, 0, 255 } },
        { "screen",   VROBlendMode::Screen,   { 1, 0, 0, 1 },    { 255, 255, 0, 255 } },
    };
    for (const Case &test : cases) {
        Stage stage(driver);
        stage.add(quad(6, 6, kColorGreen), { 0, 0, -3 });
        std::shared_ptr<VROSurface> surface = quad(2, 2, test.color);
        surface->getMaterials().front()->setBlendMode(test.mode);
        stage.add(surface, { 0, 0, -2 });
        expectColor(stage.draw().at(0, 0), test.wanted, test.name);
    }
}

void testOpacitiesOfSharedMaterial(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    // A geometry holds the sort keys of one node, so each node has its own.
    std::shared_ptr<VROSurface> left = quad(1, 1, kColorWhite), right = quad(1, 1, kColorWhite);
    right->setMaterials(left->getMaterials());
    stage.add(left, { -1, 0, -2 });
    stage.add(right, { 1, 0, -2 })->setOpacity(0.5f);
    const Image image = stage.draw();
    expectColor(image.at(-0.5f, 0), kWhite, "opaque node");
    expectColor(image.at(0.5f, 0), { 188, 188, 188, 255 }, "half transparent node with the same material");
}

void testChangingGeometry(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    stage.add(surface, { 0, 0, -2 });
    expectColor(stage.draw().at(0.4f, 0), kWhite, "surface before");
    surface->setWidth(0.5f);
    const Image image = stage.draw();
    expectColor(image.at(0.4f, 0), kBlack, "beside the narrower surface");
    expectColor(image.at(0, 0), kWhite, "the narrower surface");
}

void testPolyline(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::vector<VROVector3f> path = { { -1, 0, 0 }, { 1, 0, 0 } };
    std::shared_ptr<VROPolyline> line = VROPolyline::createPolyline(path, 0.4f);
    std::shared_ptr<VROMaterial> material = std::make_shared<VROMaterial>();
    material->setLightingModel(VROLightingModel::Constant);
    material->getDiffuse().setColor(kColorWhite);
    line->setMaterials({ material });
    line->setThickness(0.4f);
    stage.add(line, { 0, 0, -2 });
    const Image image = stage.draw();
    expectColor(image.at(0, 0), kWhite, "on the line");
    expectColor(image.at(0, 0.07f), kWhite, "inside its thickness");
    expectColor(image.at(0, 0.2f), kBlack, "above it");
    expectColor(image.at(0.56f, 0), kWhite, "in its round cap");
    expectColor(image.at(0.7f, 0), kBlack, "past its end");
}

void testText(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROText> text = VROText::createText(
        L"HHHHH", "Helvetica", 40, VROFontStyle::Normal, VROFontWeight::Regular, { 1, 1, 1, 1 }, 0, 4, 2,
        VROTextHorizontalAlignment::Center, VROTextVerticalAlignment::Center, VROLineBreakMode::None,
        VROTextClipMode::None, 0, driver);
    expect(text != nullptr, "text created");
    if (text) {
        stage.add(text, { 0, 0, -2 });
        expect(stage.draw().brightness() > 50000, "glyphs drawn");
    }
}

#pragma mark - Textures

void testTextureOrientation(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    surface->getMaterials().front()->getDiffuse().setTexture(
        texture2D(2, 2, { kTexelRed, kTexelGreen, kTexelBlue, kTexelWhite }));
    stage.add(surface, { 0, 0, -2 });
    const Image image = stage.draw();
    expectColor(image.at(-0.25f, 0.25f), kRed, "top left");
    expectColor(image.at(0.25f, 0.25f), kGreen, "top right");
    expectColor(image.at(-0.25f, -0.25f), kBlue, "bottom left");
    expectColor(image.at(0.25f, -0.25f), kWhite, "bottom right");
}

void testTextureFormats(std::shared_ptr<VRODriverVisionOS> driver) {
    struct Case { const char *name; VROTextureFormat format; VROTextureInternalFormat internal;
                  std::vector<uint8_t> texel; Color wanted; };
    const Case cases[] = {
        // Four bytes a texel; see VROImageiOS.
        { "RGB8",   VROTextureFormat::RGB8,   VROTextureInternalFormat::RGBA8,  { 0, 255, 0, 255 }, kGreen },
        { "RGB565", VROTextureFormat::RGB565, VROTextureInternalFormat::RGB565, { 0x00, 0xF8 },   kRed },
    };
    for (const Case &test : cases) {
        Stage stage(driver);
        std::vector<uint8_t> bytes;
        for (int i = 0; i < 16; i++) {
            bytes.insert(bytes.end(), test.texel.begin(), test.texel.end());
        }
        std::vector<std::shared_ptr<VROData>> data = {
            std::make_shared<VROData>((const void *)bytes.data(), (int)bytes.size())
        };
        std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
        surface->getMaterials().front()->getDiffuse().setTexture(std::make_shared<VROTexture>(
            VROTextureType::Texture2D, test.format, test.internal, false, VROMipmapMode::None, data, 4, 4,
            std::vector<uint32_t>()));
        stage.add(surface, { 0, 0, -2 });
        expectColor(stage.draw().at(0, 0), test.wanted, test.name);
    }
}

void testMipmaps(std::shared_ptr<VRODriverVisionOS> driver) {
    // The largest level is red, the next one green and all smaller ones blue.
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> sizes;
    for (int edge = 64; edge > 0; edge /= 2) {
        const Texel color = edge == 64 ? kTexelRed : edge == 32 ? kTexelGreen : kTexelBlue;
        for (int i = 0; i < edge * edge; i++) {
            bytes.insert(bytes.end(), color.begin(), color.end());
        }
        sizes.push_back(edge * edge * 4);
    }
    std::vector<std::shared_ptr<VROData>> data = {
        std::make_shared<VROData>((const void *)bytes.data(), (int)bytes.size())
    };
    std::shared_ptr<VROTexture> texture = std::make_shared<VROTexture>(
        VROTextureType::Texture2D, VROTextureFormat::RGBA8, VROTextureInternalFormat::RGBA8, true,
        VROMipmapMode::Pregenerated, data, 64, 64, sizes);
    texture->setWrapS(VROWrapMode::Repeat);
    texture->setWrapT(VROWrapMode::Repeat);

    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    surface->getMaterials().front()->getDiffuse().setTexture(texture);
    std::shared_ptr<VRONode> node = stage.add(surface, { 0, 0, -2 });
    expectColor(stage.draw().at(0, 0), kRed, "largest level up close");
    // Ten texels to a pixel.
    node->setPosition({ 0, 0, -40 });
    expectColor(stage.draw().at(0, 0), kBlue, "a small level far away");
}

void testCubeBackground(std::shared_ptr<VRODriverVisionOS> driver) {
    std::vector<std::shared_ptr<VROData>> faces;
    for (Texel color : { kTexelRed, kTexelRed, kTexelRed, kTexelRed, kTexelGreen, kTexelBlue }) {
        faces.push_back(solidData(8, color));
    }
    std::shared_ptr<VROTexture> cube = std::make_shared<VROTexture>(
        VROTextureType::TextureCube, VROTextureFormat::RGBA8, VROTextureInternalFormat::RGBA8, true,
        VROMipmapMode::None, faces, 8, 8, std::vector<uint32_t>());
    Stage stage(driver);
    stage.root()->setBackgroundCube(cube);
    stage.add(quad(1, 1, kColorWhite), { 0, 0, -2 });
    const Image image = stage.draw();
    expectColor(image.at(0.6f, 0.6f), kGreen, "the face in front");
    expectColor(image.at(0, 0), kWhite, "a surface over the background");
    stage.root()->removeBackground();
    expectColor(stage.draw().at(0.6f, 0.6f), kBlack, "after removing the background");
}

#pragma mark - Shader modifiers

void testShaderModifierUniforms(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    const std::shared_ptr<VROMaterial> &material = surface->getMaterials().front();
    std::shared_ptr<VROShaderModifier> color = std::make_shared<VROShaderModifier>(
        VROShaderEntryPoint::Surface, std::vector<std::string> {
            "uniform highp float amount;",
            "uniform highp vec2 pair;",
            "uniform highp vec3 first;",
            "uniform highp vec3 second;",
            "uniform highp vec4 four;",
            "uniform highp mat4 matrix;",
            "uniform sampler2D extra;",
            "uniform highp float bound;",
            "highp vec4 moved = matrix * vec4(second, 1.0);",
            "bool correct = amount == 2.0 && pair == vec2(3.0, 4.0) && first == vec3(5.0, 6.0, 7.0) &&",
            "    moved.xyz == vec3(9.0, 9.0, 10.0) && four == vec4(11.0, 12.0, 13.0, 14.0) && bound == 15.0 &&",
            "    mod(-1.0, 4.0) == 3.0;",
            "_surface.diffuse_color = correct ? texture(extra, _surface.diffuse_texcoord) : vec4(1.0, 0.0, 0.0, 1.0);",
        });
    color->setUniformBinder("bound", VROShaderProperty::Float,
                            [](VROUniform *uniform, const VROGeometry *, const VROMaterial *) {
        uniform->setFloat(15);
    });
    material->addShaderModifier(color);
    material->setShaderUniform("amount", 2.0f);
    material->setShaderUniform("pair", VROVector2f(3, 4));
    material->setShaderUniform("first", VROVector3f(5, 6, 7));
    material->setShaderUniform("second", VROVector3f(8, 9, 10));
    material->setShaderUniform("four", VROVector4f(11, 12, 13, 14));
    VROMatrix4f translation;
    translation.translate(1, 0, 0);
    material->setShaderUniform("matrix", translation);
    material->setShaderUniform("extra", texture2D(1, 1, { kTexelBlue }));
    stage.add(surface, { 0, 0, -2 });
    expectColor(stage.draw().at(0, 0), kBlue, "texture shown when every uniform has its value");

    material->setShaderUniform("amount", 3.0f);
    expectColor(stage.draw().at(0, 0), kRed, "after changing a uniform");
}

void testVertexModifierAndDiscard(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
    const std::shared_ptr<VROMaterial> &material = surface->getMaterials().front();
    material->addShaderModifier(std::make_shared<VROShaderModifier>(
        VROShaderEntryPoint::Geometry, std::vector<std::string> { "_geometry.position.x += 1.0;" }));
    material->addShaderModifier(std::make_shared<VROShaderModifier>(
        VROShaderEntryPoint::Fragment, std::vector<std::string> { "if (_surface.diffuse_texcoord.y > 0.5) discard;" }));
    stage.add(surface, { 0, 0, -2 });
    const Image image = stage.draw();
    expectColor(image.at(0.5f, 0.25f), kWhite, "moved surface");
    expectColor(image.at(0.5f, -0.25f), kBlack, "discarded half");
    expectColor(image.at(-0.25f, 0.25f), kBlack, "where the surface was");
}

// Every lighting model runs surface and fragment modifiers, with the names GLSL gives them.
void testModifiersOnLightingModels(std::shared_ptr<VRODriverVisionOS> driver) {
    VRORendererConfiguration config = hdr();
    config.enablePBR = true;
    for (VROLightingModel model : { VROLightingModel::Constant, VROLightingModel::Lambert, VROLightingModel::Phong,
                                    VROLightingModel::Blinn, VROLightingModel::PhysicallyBased }) {
        Stage stage(driver, config);
        std::shared_ptr<VROSurface> surface = quad(2, 2, kColorWhite);
        const std::shared_ptr<VROMaterial> &material = surface->getMaterials().front();
        material->setLightingModel(model);
        material->addShaderModifier(std::make_shared<VROShaderModifier>(
            VROShaderEntryPoint::Geometry, std::vector<std::string> {
                "_geometry.tangent = vec4(0.0, 0.0, 0.0, 1.0);",
                "_transforms.model_matrix[3].x += 0.5 * normal_matrix[0].x + camera_position.x;" }));
        material->addShaderModifier(std::make_shared<VROShaderModifier>(
            VROShaderEntryPoint::Surface, std::vector<std::string> {
                "_surface.specular_color = vec3(0.0);",
                "_surface.diffuse_intensity *= _surface.roughness_intensity * _surface.metalness_intensity;",
                "_surface.diffuse_color = v_texcoord.x > 0.5 ? vec4(0.0, 1.0, 0.0, 1.0) : v_color;" }));
        material->addShaderModifier(std::make_shared<VROShaderModifier>(
            VROShaderEntryPoint::Fragment, std::vector<std::string> {
                "if (v_surface_position.y < 0.0) _output_color.rgb = vec3(0.0, 0.0, 1.0);" }));
        stage.add(surface, { 0, 0, -2 });
        std::shared_ptr<VROLight> ambient = std::make_shared<VROLight>(VROLightType::Ambient);
        ambient->setColor({ 1, 1, 1 });
        ambient->setIntensity(1000);
        stage.root()->addLight(ambient);
        const Image image = stage.draw();
        const std::string name = " in lighting model " + std::to_string((int)model);
        expectColor(image.at(0.7f, 0.25f), kGreen, "surface modifier" + name);
        expectColor(image.at(0, 0.25f), kWhite, "vertex colour" + name);
        expectColor(image.at(0.25f, -0.25f), kBlue, "fragment modifier" + name);
        expectColor(image.at(-0.4f, 0.25f), kBlack, "where the surface was moved from" + name);
    }
}

#pragma mark - Portals

// A square frame of the given colour, 1 wide, with a hole in the middle of 0.5.
std::shared_ptr<VROPortalFrame> portalFrame(Texel border) {
    const Texel hole = {{ 0, 0, 0, 0 }};
    std::vector<Texel> texels;
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            const bool inside = x >= 2 && x < 6 && y >= 2 && y < 6;
            texels.push_back(inside ? hole : border);
        }
    }
    std::shared_ptr<VROSurface> surface = quad(1, 1, kColorWhite);
    surface->getMaterials().front()->getDiffuse().setTexture(texture2D(8, 8, texels));
    std::shared_ptr<VROPortalFrame> frame = std::make_shared<VROPortalFrame>();
    frame->setGeometry(surface);
    return frame;
}

void checkPortals(std::shared_ptr<VRODriverVisionOS> driver, VRORendererConfiguration config) {
    Stage stage(driver, config);
    stage.root()->setBackgroundCube(kColorBlue);

    std::vector<std::shared_ptr<VROPortal>> portals;
    const VROVector4f colors[] = { kColorRed, kColorGreen };
    for (int i = 0; i < 2; i++) {
        std::shared_ptr<VROPortal> portal = std::make_shared<VROPortal>();
        portal->setBackgroundCube(colors[i]);
        std::shared_ptr<VROPortalFrame> frame = portalFrame(kTexelWhite);
        frame->setPosition({ i == 0 ? -0.75f : 0.75f, 0, -2 });
        portal->setPortalEntrance(frame);
        stage.root()->addChildNode(portal);
        portals.push_back(portal);
    }
    // In the left portal's world, across both holes: only the left one shows it.
    std::shared_ptr<VROSurface> bar = quad(8, 0.2f, { 1, 1, 0, 1 });
    stage.add(bar, { 0, 0, -4 }, portals[0]);

    const Image image = stage.draw();
    const Color yellow = { 255, 255, 0, 255 };
    expectColor(image.at(-0.375f, 0.08f), kRed, "the left portal's background");
    expectColor(image.at(-0.375f, 0), yellow, "an object behind the left portal");
    expectColor(image.at(0.375f, 0.08f), kGreen, "the right portal's background");
    expectColor(image.at(0.375f, 0), kGreen, "the same place in the right portal");
    expectColor(image.at(-0.57f, 0.08f), kWhite, "the left portal's frame");
    expectColor(image.at(0, 0), kBlue, "the outer world between the portals");
    expectColor(image.at(-0.375f, 0.6f), kBlue, "the outer world above");

    // Something in front of a portal covers it.
    stage.add(quad(0.2f, 0.2f, { 1, 0, 1, 1 }), { -0.375f, 0, -1 });
    expectColor(stage.draw().at(-0.375f, 0), { 255, 0, 255, 255 }, "an object in front of the portal");
}

void testPortalsOnDisplay(std::shared_ptr<VRODriverVisionOS> driver) { checkPortals(driver, plain()); }
void testPortalsWithHDR(std::shared_ptr<VRODriverVisionOS> driver) { checkPortals(driver, hdr()); }

#pragma mark - Lighting and shadows

void testShadow(std::shared_ptr<VRODriverVisionOS> driver) {
    for (bool shadows : { false, true }) {
        VRORendererConfiguration config = hdr();
        config.enableShadows = shadows;
        Stage stage(driver, config);
        // A wall behind a small occluder, lit from the camera's upper left.
        std::shared_ptr<VROSurface> wall = VROSurface::createSurface(8, 8);
        wall->getMaterials().front()->setLightingModel(VROLightingModel::Lambert);
        std::shared_ptr<VRONode> wallNode = stage.add(wall, { 0, 0, -4 });
        std::shared_ptr<VROBox> box = VROBox::createBox(0.6f, 0.6f, 0.1f);
        box->getMaterials().front()->setLightingModel(VROLightingModel::Lambert);
        stage.add(box, { -1, 0, -3 });

        std::shared_ptr<VROLight> light = std::make_shared<VROLight>(VROLightType::Directional);
        light->setColor({ 1, 1, 1 });
        light->setIntensity(1000);
        light->setDirection({ 1, 0, -1 });
        light->setCastsShadow(true);
        light->setShadowOpacity(1);
        light->setShadowOrthographicSize(8);
        light->setShadowNearZ(0.1f);
        light->setShadowFarZ(10);
        light->setPosition({ -4, 0, 0 });
        light->setShadowBias(0.01f);
        stage.root()->addLight(light);

        const Image image = stage.draw(5);
        // The light moves the shadow one to the right over the unit of distance.
        const Color inShadow = image.at(0, 0), lit = image.at(0.5f, 0.5f);
        expect(lit.brightness() > 200, "lit wall: got " + lit.string());
        if (shadows) {
            expect(inShadow.brightness() < lit.brightness() / 2,
                   "wall in the shadow: got " + inShadow.string() + " beside " + lit.string());
        } else {
            expectColor(inShadow, lit, "wall without shadows");
        }
    }
}

void testLightsPerNode(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROMaterial> material = std::make_shared<VROMaterial>();
    material->setLightingModel(VROLightingModel::Lambert);
    int mask = 1;
    for (VROVector3f color : { VROVector3f(1, 0, 0), VROVector3f(0, 1, 0) }) {
        std::shared_ptr<VROLight> light = std::make_shared<VROLight>(VROLightType::Directional);
        light->setColor(color);
        light->setIntensity(1000);
        light->setDirection({ 0, 0, -1 });
        light->setInfluenceBitMask(mask);
        stage.root()->addLight(light);
        std::shared_ptr<VROSurface> surface = VROSurface::createSurface(1, 1);
        surface->setMaterials({ material });
        stage.add(surface, { mask == 1 ? -1.0f : 1.0f, 0, -2 })->setLightReceivingBitMask(mask);
        mask <<= 1;
    }
    const Image image = stage.draw();
    const Color left = image.at(-0.5f, 0), right = image.at(0.5f, 0);
    expect(left.r > 150 && left.g < 20, "one material under a red light: got " + left.string());
    expect(right.g > 150 && right.r < 20, "and under a green one: got " + right.string());
}

void testLightingEnvironment(std::shared_ptr<VRODriverVisionOS> driver) {
    VRORendererConfiguration config = hdr();
    config.enablePBR = true;
    Stage stage(driver, config);
    std::shared_ptr<VROSphere> sphere = VROSphere::createSphere(1, 32, 32, true);
    const std::shared_ptr<VROMaterial> &material = sphere->getMaterials().front();
    material->setLightingModel(VROLightingModel::PhysicallyBased);
    material->getDiffuse().setColor(kColorWhite);
    material->getRoughness().setColor({ 0.8f, 0, 0, 1 });
    material->getMetalness().setColor({ 1, 0, 0, 1 });
    stage.add(sphere, { 0, 0, -3 });
    expectColor(stage.draw().at(0, 0), kBlack, "metal with no light and no environment");

    stage.root()->setLightingEnvironment(texture2D(2, 2, { kTexelGreen, kTexelGreen, kTexelGreen, kTexelGreen }));
    // The environment is processed one phase a frame.
    const Color lit = stage.draw(8).at(0, 0);
    expect(lit.g > 100 && lit.r < 40 && lit.b < 40, "metal in a green environment: got " + lit.string());
}

#pragma mark - HDR, bloom and image effects

void testToneMappingMask(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver, hdr());
    std::shared_ptr<VROSurface> mapped = quad(1, 1, kColorWhite);
    mapped->getMaterials().front()->setNeedsToneMapping(true);
    stage.add(mapped, { -1, 0, -2 });
    stage.add(quad(1, 1, kColorWhite), { 1, 0, -2 });
    const Image image = stage.draw();
    expectColor(image.at(0.5f, 0), kWhite, "material that opts out of tone mapping");
    expect(image.at(-0.5f, 0).r < 245, "material that is tone mapped: got " + image.at(-0.5f, 0).string());
}

void testBloom(std::shared_ptr<VRODriverVisionOS> driver) {
    for (bool bloom : { false, true }) {
        VRORendererConfiguration config = hdr();
        config.enableBloom = true;
        Stage stage(driver, config);
        std::shared_ptr<VROSurface> surface = quad(1, 1, kColorWhite);
        if (bloom) {
            surface->getMaterials().front()->setBloomThreshold(0.1f);
        }
        stage.add(surface, { 0, 0, -2 });
        const Image image = stage.draw();
        const Color beside = image.at(0.265f, 0);
        if (bloom) {
            expect(beside.brightness() > 60, "glow beside the surface: got " + beside.string());
        } else {
            expectColor(beside, kBlack, "beside a surface that does not bloom");
        }
        expect(image.at(0, 0).brightness() > 600, "the surface: got " + image.at(0, 0).string());
    }
}

void testImageEffects(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver, hdr());
    // A red quarter at the top left and a green one at the bottom right.
    stage.add(quad(2, 2, kColorRed), { -1, 1, -2 });
    stage.add(quad(2, 2, kColorGreen), { 1, -1, -2 });
    const Image original = stage.draw();
    expectColor(original.at(-0.5f, 0.5f), kRed, "scene without effects");

    std::shared_ptr<VROPostProcessEffectFactory> factory =
        stage.renderer->getChoreographer()->getPostProcessEffectFactory();
    auto drawWith = [&](VROPostProcessEffect effect) {
        factory->clearAllEffects();
        factory->enableEffect(effect, stage.driver);
        return stage.draw(1);
    };

    Image image = drawWith(VROPostProcessEffect::GrayScale);
    const Color gray = image.at(-0.5f, 0.5f);
    expect(gray.r == gray.g && gray.g == gray.b && gray.r > 90, "grayscale: got " + gray.string());
    expect(image.at(0.5f, -0.5f).r > gray.r, "grayscale of green is lighter and still at the bottom right");

    image = drawWith(VROPostProcessEffect::Inverted);
    expectColor(image.at(-0.5f, 0.5f), { 0, 255, 255, 255 }, "inverted red");
    expectColor(image.at(0.5f, 0.5f), kWhite, "inverted black");

    image = drawWith(VROPostProcessEffect::ThermalVision);
    const Color cold = image.at(0.5f, 0.5f);
    expect(cold.b > 200 && cold.r < 60, "thermal vision of black: got " + cold.string());

    const std::pair<const char *, VROPostProcessEffect> others[] = {
        { "sepia",      VROPostProcessEffect::Sepia },
        { "sin city",   VROPostProcessEffect::SinCity },
        { "barallel",   VROPostProcessEffect::BarallelDistortion },
        { "pincushion", VROPostProcessEffect::PincushionDistortion },
        { "toonify",    VROPostProcessEffect::Toonify },
        { "pixelated",  VROPostProcessEffect::Pixelated },
        { "cross hatch", VROPostProcessEffect::CrossHatch },
        { "swirl",      VROPostProcessEffect::SwirlDistortion },
        { "zoom",       VROPostProcessEffect::ZoomInDistortion },
    };
    for (const auto &other : others) {
        image = drawWith(other.second);
        expect(image.brightness() > 1000000, std::string(other.first) + " draws an image");
        // Zooming, and symmetric distortions, leave these four flat quarters as they were.
        if (other.second == VROPostProcessEffect::Sepia || other.second == VROPostProcessEffect::SinCity ||
            other.second == VROPostProcessEffect::CrossHatch) {
            expect(image.bgra != original.bgra, std::string(other.first) + " changes the image");
        } else if (other.second != VROPostProcessEffect::SwirlDistortion) {
            const Color corner = image.at(-0.7f, 0.7f);
            expect(corner.r > 100 && corner.g < 60, std::string(other.first) + " is upright: got " + corner.string());
        }
    }

    factory->clearAllEffects();
    expectColor(stage.draw(1).at(-0.5f, 0.5f), kRed, "after clearing the effects");
}

void testImageEffectMask(std::shared_ptr<VRODriverVisionOS> driver) {
    VRORendererConfiguration config = hdr();
    config.enableBloom = true;
    Stage stage(driver, config);
    stage.draw(1);  // creates the choreographer
    stage.renderer->getChoreographer()->setPostProcessMaskEnabled(true);
    std::shared_ptr<VROSurface> masked = quad(1.5f, 1.5f, kColorRed);
    masked->getMaterials().front()->setPostProcessMask(true);
    stage.add(masked, { -1, 0, -2 });
    stage.add(quad(1.5f, 1.5f, kColorRed), { 1, 0, -2 });
    stage.renderer->getChoreographer()->getPostProcessEffectFactory()->enableEffect(
        VROPostProcessEffect::GrayScale, stage.driver);
    const Image image = stage.draw();
    const Color left = image.at(-0.5f, 0), right = image.at(0.5f, 0);
    expect(left.g > 60, "masked material gets the effect: got " + left.string());
    expect(right.r > 200 && right.g < 30, "the other keeps its colour: got " + right.string());
}

#pragma mark - Render targets

void testBlits(std::shared_ptr<VRODriverVisionOS> driver) {
    Stage stage(driver);
    std::shared_ptr<VROSurface> half = quad(4, 2, kColorRed);
    std::shared_ptr<VROSurface> full = quad(4, 4, kColorGreen);
    // Drawn by hand below, so their nodes are not in the scene.
    const VROViewport viewport(0, 0, 64, 64);
    auto target = [&](VRORenderTargetType type) {
        std::shared_ptr<VRORenderTarget> target = driver->newRenderTarget(type, 1, 1, false, true);
        target->setViewport(viewport);
        expect(target->hydrate(), "render target allocated");
        return target;
    };
    std::shared_ptr<VRORenderTarget> source  = target(VRORenderTargetType::ColorTextureHDR16);
    std::shared_ptr<VRORenderTarget> flipped = target(VRORenderTargetType::ColorTexture);
    std::shared_ptr<VRORenderTarget> stenciled = target(VRORenderTargetType::ColorTexture);
    std::shared_ptr<VRORenderTarget> raw = driver->newRenderTarget(VRORenderTargetType::DepthTextureRaw, 1, 1, false, false);
    raw->setViewport(viewport);
    expect(raw->hydrate(), "depth target allocated");

    auto drawAt = [&](std::shared_ptr<VROSurface> surface, VROVector3f position, const VRORenderContext &context) {
        std::shared_ptr<VROMaterial> material = surface->getMaterials().front();
        VROMatrix4f transform;
        transform.translate(position);
        material->bindShader(0, {}, context, stage.driver);
        material->bindProperties(stage.driver);
        surface->render(0, material, transform, VROMatrix4f(), 1, context, stage.driver);
    };

    // Shows a target's texture on part of the display.
    std::vector<std::pair<std::shared_ptr<VROSurface>, VROVector3f>> shown;
    auto show = [&](std::shared_ptr<VRORenderTarget> target, float x) {
        std::shared_ptr<VROSurface> surface = quad(1, 1, kColorWhite);
        surface->getMaterials().front()->getDiffuse().setTexture(target->getTexture(0));
        shown.push_back({ surface, { x, 0, -2 } });
    };
    show(flipped, -1.25f);
    show(stenciled, 0);
    show(raw, 1.25f);

    stage.afterScene = [&](const VRORenderContext &context) {
        // Red over the top half, at distance 2, incrementing the stencil.
        driver->bindRenderTarget(source, VRORenderTargetUnbindOp::None);
        source->enablePortalStencilWriting(VROFace::FrontAndBack);
        source->setPortalStencilPassFunction(VROFace::FrontAndBack, VROStencilFunc::Equal, 0);
        drawAt(half, { 0, 1, -2 }, context);
        source->disablePortalStencilWriting(VROFace::FrontAndBack);

        source->blitColor(flipped, true, stage.driver);
        source->blitDepth(raw);
        driver->bindRenderTarget(stenciled, VRORenderTargetUnbindOp::None);
        source->blitStencil(stenciled, false, stage.driver);
        // Only where the stencil was written.
        stenciled->setPortalStencilPassFunction(VROFace::FrontAndBack, VROStencilFunc::Equal, 1);
        drawAt(full, { 0, 0, -2 }, context);
        driver->setStencilTestEnabled(false);

        driver->bindRenderTarget(driver->getDisplay(), VRORenderTargetUnbindOp::None);
        for (const auto &surface : shown) {
            drawAt(surface.first, surface.second, context);
        }
    };
    const Image image = stage.draw();
    expectColor(image.at(-0.625f, -0.12f), kRed, "flipped colour, bottom");
    expectColor(image.at(-0.625f, 0.12f), kBlack, "flipped colour, top");
    expectColor(image.at(0, 0.12f), kGreen, "drawn through the copied stencil");
    expectColor(image.at(0, -0.12f), kBlack, "outside the copied stencil");
    expect(image.at(0.625f, 0.12f).r < image.at(0.625f, -0.12f).r,
           "copied depth is nearer at the top: got " + image.at(0.625f, 0.12f).string() + " above " +
           image.at(0.625f, -0.12f).string());
    stage.afterScene = nullptr;
}

} // namespace

int runRenderTests(std::shared_ptr<VRODriverVisionOS> driver, const std::vector<std::string> &filters) {
    const std::pair<const char *, void (*)(std::shared_ptr<VRODriverVisionOS>)> tests[] = {
        { "constant color",      testConstantColor },
        { "colors are srgb",     testColorsAreSRGB },
        { "constant ambient",    testConstantIgnoresAmbientLight },
        { "depth",               testDepth },
        { "color mask",          testColorWriteMask },
        { "culling",             testCulling },
        { "blending",            testBlending },
        { "shared material",     testOpacitiesOfSharedMaterial },
        { "changing geometry",   testChangingGeometry },
        { "polyline",            testPolyline },
        { "text",                testText },
        { "texture orientation", testTextureOrientation },
        { "texture formats",     testTextureFormats },
        { "mipmaps",             testMipmaps },
        { "cube background",     testCubeBackground },
        { "modifier uniforms",   testShaderModifierUniforms },
        { "modifier vertex",     testVertexModifierAndDiscard },
        { "modifiers on models", testModifiersOnLightingModels },
        { "portals on display",  testPortalsOnDisplay },
        { "portals with hdr",    testPortalsWithHDR },
        { "lights per node",     testLightsPerNode },
        { "shadow",              testShadow },
        { "environment",         testLightingEnvironment },
        { "tone mapping",        testToneMappingMask },
        { "bloom",               testBloom },
        { "image effects",       testImageEffects },
        { "image effect mask",   testImageEffectMask },
        { "blits",               testBlits },
    };
    gFailures = 0;
    gChecks = 0;
    for (const auto &test : tests) {
        bool wanted = filters.empty();
        for (const std::string &filter : filters) {
            wanted = wanted || std::string(test.first).find(filter) != std::string::npos;
        }
        if (!wanted) {
            continue;
        }
        gTest = test.first;
        const int before = gFailures;
        @autoreleasepool {
            test.second(driver);
        }
        std::printf("%s %s\n", gFailures == before ? "  ok" : "FAIL", test.first);
    }
    std::printf("render: %d of %d checks passed\n", gChecks - gFailures, gChecks);
    return gFailures;
}
