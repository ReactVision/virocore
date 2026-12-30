//
//  VRORiveContentMetal.mm
//  ViroKit
//
//  VRORiveContent on the Metal driver (visionOS, macOS): Rive draws into a
//  texture this backend owns, which the scene samples in the same frame.
//
//  Ordering: a frame is committed in its own command buffer, on the queue of the
//  frame's command buffer, from onFrameWillRender. That is before the frame's
//  own commit, so the GPU runs Rive first, and Metal's hazard tracking orders
//  the write against the earlier frame that may still be sampling the texture.
//  One texture is therefore enough. This breaks if a host calls -enqueue on the
//  frame's command buffer before rendering, which reserves an earlier place.
//
//  Colour: Rive writes sRGB-encoded bytes into RGBA8Unorm. The scene samples the
//  same memory through an RGBA8Unorm_sRGB view, because the Metal driver shades
//  in linear space into an sRGB drawable (VRODriverVisionOS::newTextureSubstrate).
//
//  Built without ARC, like the rest of the Metal driver: texture references are
//  retained and released by hand.
//

#include "VRODefines.h"

#if VIRO_WITH_RIVE && VRO_METAL

#if __has_feature(objc_arc)
#error "VRORiveContentMetal.mm retains by hand; build it with -fno-objc-arc"
#endif

#include "VRORiveContentBackend.h"
#include "VRORiveMetalScene.h"

#include "VRODriverMetal.h"
#include "VROMetalRenderPassHost.h"
#include "VROTexture.h"
#include "VROTextureSubstrateMetal.h"

#import <Metal/Metal.h>

namespace {

/*
 VROTextureSubstrateMetal does not retain the texture it is given. This one
 does, so a material can go on showing the last frame after the content is gone.
 */
class VRORiveTextureSubstrateMetal : public VROTextureSubstrateMetal {
public:
    VRORiveTextureSubstrateMetal() :
        VROTextureSubstrateMetal(nil) {
        // No mipmaps: the texture has one level.
        setSamplerModes(VROWrapMode::Clamp, VROWrapMode::Clamp,
                        VROFilterMode::Linear, VROFilterMode::Linear, VROFilterMode::None);
    }
    virtual ~VRORiveTextureSubstrateMetal() {
        show(nil);
    }

    void show(id <MTLTexture> texture) {
        id <MTLTexture> previous = getTexture();
        setTexture([texture retain]);
        // Command buffers in flight hold their own reference.
        [previous release];
    }
};

class VRORiveContentBackendMetal : public VRORiveContentBackend {
public:
    VRORiveContentBackendMetal(std::shared_ptr<VRODriver> driver,
                               std::unique_ptr<VRORiveMetalScene> scene) :
        _driver(driver),
        _scene(std::move(scene)),
        _substrate(new VRORiveTextureSubstrateMetal()),
        _texture(std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                              VROTextureInternalFormat::RGBA8,
                                              std::unique_ptr<VROTextureSubstrate>(_substrate))) {
    }

    virtual ~VRORiveContentBackendMetal() {
        // First, so nothing is drawing into the target when it goes.
        _scene.reset();
        [_target release];
    }

    // Allocates the first texture, so there is one to put on a material.
    bool initialize(int widthPx, int heightPx, std::string *error) {
        std::shared_ptr<VRODriver> driver = _driver.lock();
        VRODriverMetal *metal = dynamic_cast<VRODriverMetal *>(driver.get());
        id <MTLTexture> view = nil;
        _target = newTarget(metal->getDevice(), widthPx, heightPx, &view, error);
        if (!_target) {
            return false;
        }
        _substrate->show(view);
        [view release];
        return true;
    }

    VRORiveScene &getScene() override {
        return *_scene;
    }
    std::shared_ptr<VROTexture> getTexture() override {
        return _texture;
    }

    FrameStatus beginFrame(std::string *error) override {
        return _scene->pollFrames(error);
    }

    bool canRender() override {
        return _scene->canRender();
    }

    bool render(int widthPx, int heightPx, std::string *error) override {
        std::shared_ptr<VRODriver> driver = _driver.lock();
        VRODriverMetal *metal = dynamic_cast<VRODriverMetal *>(driver.get());
        if (!metal) {
            *error = "the driver is gone";
            return false;
        }
        // The visionOS host encodes its frames on a queue of its own, not on the
        // driver's, and commit order only holds within a queue. Outside a frame,
        // and in hosts that use the driver's queue, the two are the same.
        VROMetalRenderPassHost *host = dynamic_cast<VROMetalRenderPassHost *>(driver.get());
        id <MTLCommandBuffer> frame = host ? host->getFrameCommandBuffer() : nil;
        id <MTLCommandQueue> queue = frame ? [frame commandQueue] : metal->getCommandQueue();

        if ([_target width] == (NSUInteger) widthPx && [_target height] == (NSUInteger) heightPx) {
            return _scene->render((void *) queue, (void *) _target, error) != 0;
        }

        // A new size: the old texture stays up until the new one is drawn.
        id <MTLTexture> view = nil;
        id <MTLTexture> target = newTarget(metal->getDevice(), widthPx, heightPx, &view, error);
        if (!target) {
            return false;
        }
        const bool submitted = _scene->render((void *) queue, (void *) target, error) != 0;
        if (submitted) {
            _substrate->show(view);
            [_target release];
            _target = [target retain];
        }
        [view release];
        [target release];
        return submitted;
    }

private:
    std::weak_ptr<VRODriver> _driver;
    std::unique_ptr<VRORiveMetalScene> _scene;
    // Owned by _texture.
    VRORiveTextureSubstrateMetal *_substrate;
    std::shared_ptr<VROTexture> _texture;
    // Retained. The substrate retains an sRGB view of it.
    id <MTLTexture> _target = nil;

    // Returns a texture to draw into and, in *view, the sRGB view of it to sample.
    // Both are retained for the caller. Nil with *error set when Metal cannot
    // allocate them.
    static id <MTLTexture> newTarget(id <MTLDevice> device, int widthPx, int heightPx,
                                     id <MTLTexture> *view, std::string *error) {
        MTLTextureDescriptor *descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:widthPx
                                                              height:heightPx
                                                           mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                           MTLTextureUsagePixelFormatView;
        descriptor.storageMode = MTLStorageModePrivate;
        id <MTLTexture> target = [device newTextureWithDescriptor:descriptor];
        target.label = @"VRORiveContent";
        *view = [target newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        if (!*view) {
            [target release];
            *error = "could not allocate the texture";
            return nil;
        }
        return target;
    }
};

} // namespace

std::unique_ptr<VRORiveContentBackend> VRORiveContentBackend::create(std::shared_ptr<VRODriver> driver,
                                                                     int widthPx, int heightPx,
                                                                     const VRORiveContentOptions &options,
                                                                     std::string *error) {
    VRODriverMetal *metal = dynamic_cast<VRODriverMetal *>(driver.get());
    if (!metal) {
        *error = "the driver is not a Metal driver";
        return nullptr;
    }
    std::unique_ptr<VRORiveMetalScene> scene =
        VRORiveMetalScene::create((void *) metal->getDevice(), options, error);
    if (!scene) {
        return nullptr;
    }
    std::unique_ptr<VRORiveContentBackendMetal> backend(
        new VRORiveContentBackendMetal(driver, std::move(scene)));
    if (!backend->initialize(widthPx, heightPx, error)) {
        return nullptr;
    }
    return std::unique_ptr<VRORiveContentBackend>(std::move(backend));
}

#endif // VIRO_WITH_RIVE && VRO_METAL
