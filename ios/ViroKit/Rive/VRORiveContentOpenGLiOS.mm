//
//  VRORiveContentOpenGLiOS.mm
//  ViroKit
//
//  VRORiveContent on the iOS OpenGL ES driver. Rive still draws with Metal, into
//  IOSurface-backed pixel buffers that OpenGL ES samples through a
//  CVOpenGLESTextureCache, as video textures are.
//
//  Metal and OpenGL ES do not order each other's work, so both directions are
//  explicit, over a ring of three buffers:
//    - GL is shown a buffer only after its Metal command buffer has completed.
//      That is polled once per frame and never waited for, so a Rive frame
//      appears one or two display frames after it was drawn.
//    - Metal draws into a buffer again only once GL has finished every command
//      that could have sampled it: a fence is put into the GL stream when the
//      buffer stops being shown, and the buffer is free when it has signalled.
//  With no free buffer the content skips the frame and makes up the time.
//
//  Everything but the destructor needs the driver's EAGLContext current, which
//  it is in onFrameWillRender. Built with ARC, as the ViroKit target is.
//

#include "VRODefines.h"

#if VIRO_WITH_RIVE && VRO_PLATFORM_IOS && !VRO_METAL

#if !__has_feature(objc_arc)
#error "VRORiveContentOpenGLiOS.mm needs -fobjc-arc"
#endif

#include "VRORiveContentBackend.h"
#include "VRORiveMetalScene.h"

#include "VRODriverOpenGL.h"
#include "VROTexture.h"
#include "VROTextureSubstrateOpenGL.h"

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <OpenGLES/EAGL.h>

#include <cstring>

namespace {

const int kNumBuffers = 3;

/*
 Shows a CVOpenGLESTexture and keeps it, and so its pixel buffer, alive for as
 long as it is shown. A material can go on showing the last frame after the
 content is gone.
 */
class VRORiveTextureSubstrateOpenGL : public VROTextureSubstrateOpenGL {
public:
    explicit VRORiveTextureSubstrateOpenGL(std::shared_ptr<VRODriverOpenGL> driver) :
        VROTextureSubstrateOpenGL(GL_TEXTURE_2D, 0, driver, false),
        _shown(NULL) {
    }
    virtual ~VRORiveTextureSubstrateOpenGL() {
        show(NULL);
    }

    void show(CVOpenGLESTextureRef texture) {
        CVOpenGLESTextureRef previous = _shown;
        _shown = texture ? (CVOpenGLESTextureRef) CFRetain(texture) : NULL;
        setTexture(texture ? CVOpenGLESTextureGetName(texture) : 0);
        if (previous) {
            CFRelease(previous);
        }
    }

private:
    CVOpenGLESTextureRef _shown;
};

// One pixel buffer and its two views.
struct Buffer {
    CVPixelBufferRef pixels = NULL;
    CVMetalTextureRef metal = NULL;
    CVOpenGLESTextureRef gl = NULL;
    // The Rive frame being drawn into it, 0 for none.
    uint64_t frame = 0;
    // Signalled once GL has finished sampling it, null when it never has.
    GLsync sampled = NULL;

    bool isEmpty() const { return pixels == NULL; }

    // The sync needs a current context; the rest does not.
    void clear(bool deleteSync) {
        if (gl) { CFRelease(gl); }
        if (metal) { CFRelease(metal); }
        if (pixels) { CVPixelBufferRelease(pixels); }
        if (sampled && deleteSync) { glDeleteSync(sampled); }
        *this = Buffer();
    }
};

class VRORiveContentBackendOpenGLiOS : public VRORiveContentBackend {
public:
    VRORiveContentBackendOpenGLiOS(std::shared_ptr<VRODriverOpenGL> driver, id <MTLDevice> device,
                                   std::unique_ptr<VRORiveMetalScene> scene) :
        _driver(driver),
        _device(device),
        _queue([device newCommandQueue]),
        _scene(std::move(scene)),
        _substrate(new VRORiveTextureSubstrateOpenGL(driver)),
        _texture(std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                              VROTextureInternalFormat::RGBA8,
                                              std::unique_ptr<VROTextureSubstrate>(_substrate))) {
    }

    virtual ~VRORiveContentBackendOpenGLiOS() {
        // First, so nothing is drawing into the buffers when they go.
        _scene.reset();
        // Off the render thread the syncs are left to go with the context.
        clearBuffers(_context != nil && [EAGLContext currentContext] == _context);
        if (_glCache) { CFRelease(_glCache); }
        if (_metalCache) { CFRelease(_metalCache); }
    }

    VRORiveScene &getScene() override {
        return *_scene;
    }
    std::shared_ptr<VROTexture> getTexture() override {
        return _texture;
    }

    FrameStatus beginFrame(std::string *error) override {
        int newest = -1;
        for (int i = 0; i < kNumBuffers; i++) {
            Buffer &buffer = _buffers[i];
            if (buffer.frame == 0) {
                continue;
            }
            std::string ignored;
            switch (_scene->getFrameState(buffer.frame, &ignored)) {
                case VRORiveMetalScene::FrameState::Pending:
                    break;
                case VRORiveMetalScene::FrameState::Failed:
                    buffer.frame = 0;
                    break;
                case VRORiveMetalScene::FrameState::Completed:
                    if (newest < 0 || buffer.frame > _buffers[newest].frame) {
                        if (newest >= 0) {
                            _buffers[newest].frame = 0;
                        }
                        newest = i;
                    } else {
                        buffer.frame = 0;
                    }
                    break;
            }
        }
        if (newest >= 0) {
            _buffers[newest].frame = 0;
            show(newest);
        }
        return _scene->pollFrames(error);
    }

    bool canRender() override {
        // Before the first buffers exist, render() makes them.
        return _scene->canRender() && (_buffers[0].isEmpty() || findFreeBuffer() >= 0);
    }

    bool render(int widthPx, int heightPx, std::string *error) override {
        if (_width != widthPx || _height != heightPx) {
            if (!createBuffers(widthPx, heightPx, error)) {
                return false;
            }
        }
        const int index = findFreeBuffer();
        if (index < 0) {
            *error = "no free buffer";
            return false;
        }
        Buffer &buffer = _buffers[index];
        const uint64_t frame = _scene->render((__bridge void *) _queue,
                                              (__bridge void *) CVMetalTextureGetTexture(buffer.metal),
                                              error);
        if (frame == 0) {
            return false;
        }
        buffer.frame = frame;
        return true;
    }

private:
    std::weak_ptr<VRODriverOpenGL> _driver;
    id <MTLDevice> _device;
    id <MTLCommandQueue> _queue;
    std::unique_ptr<VRORiveMetalScene> _scene;
    // Owned by _texture.
    VRORiveTextureSubstrateOpenGL *_substrate;
    std::shared_ptr<VROTexture> _texture;

    EAGLContext *_context = nil;
    CVOpenGLESTextureCacheRef _glCache = NULL;
    CVMetalTextureCacheRef _metalCache = NULL;

    Buffer _buffers[kNumBuffers];
    int _width = 0;
    int _height = 0;
    // The buffer on _texture; -1 when it shows none of the current ones.
    int _shown = -1;

    int findFreeBuffer() {
        for (int i = 0; i < kNumBuffers; i++) {
            Buffer &buffer = _buffers[i];
            if (buffer.isEmpty() || i == _shown || buffer.frame != 0) {
                continue;
            }
            if (buffer.sampled) {
                const GLenum status = glClientWaitSync(buffer.sampled,
                                                       GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                if (status == GL_TIMEOUT_EXPIRED) {
                    continue;
                }
                glDeleteSync(buffer.sampled);
                buffer.sampled = NULL;
            }
            return i;
        }
        return -1;
    }

    // Called before any of the frame's draws, so commands that sampled the
    // buffer shown until now are all ahead of its fence.
    void show(int index) {
        if (_shown >= 0) {
            _buffers[_shown].sampled = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        } else {
            // This drops the last reference to a texture of the previous size.
            unbindTextures();
        }
        _substrate->show(_buffers[index].gl);
        _shown = index;
    }

    // The driver skips a bind when it believes the name is bound already. Names
    // of deleted textures come back, so it must not remember any of ours.
    void unbindTextures() {
        std::shared_ptr<VRODriverOpenGL> driver = _driver.lock();
        if (!driver) {
            return;
        }
        for (int unit = 0; unit < kMaxTextureUnits; unit++) {
            driver->bindTexture(GL_TEXTURE0 + unit, GL_TEXTURE_2D, 0);
        }
    }

    void clearBuffers(bool deleteSyncs) {
        for (Buffer &buffer : _buffers) {
            buffer.clear(deleteSyncs);
        }
        _shown = -1;
        _width = 0;
        _height = 0;
    }

    bool createCaches(std::string *error) {
        EAGLContext *context = [EAGLContext currentContext];
        if (!context) {
            *error = "no current EAGLContext; frames are drawn on the render thread only";
            return false;
        }
        if (!_glCache &&
            CVOpenGLESTextureCacheCreate(kCFAllocatorDefault, NULL, context, NULL, &_glCache)) {
            *error = "could not create a GL texture cache";
            return false;
        }
        if (!_metalCache &&
            CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, _device, NULL, &_metalCache)) {
            *error = "could not create a Metal texture cache";
            return false;
        }
        _context = context;
        return true;
    }

    // Replaces the ring. The texture goes on showing the old size until a frame
    // of the new one has completed.
    bool createBuffers(int widthPx, int heightPx, std::string *error) {
        std::shared_ptr<VRODriverOpenGL> driver = _driver.lock();
        if (!driver) {
            *error = "the driver is gone";
            return false;
        }
        if (!createCaches(error)) {
            return false;
        }
        const bool first = _buffers[0].isEmpty() && _substrate->getTexture().second == 0;
        // Metal's command buffers keep what they are still drawing into.
        clearBuffers(true);
        unbindTextures();
        CVOpenGLESTextureCacheFlush(_glCache, 0);
        CVMetalTextureCacheFlush(_metalCache, 0);

        // Decode when sampled if the driver shades in linear space, like video.
        const bool sRGB = driver->getColorRenderingMode() != VROColorRenderingMode::NonLinear;
        for (Buffer &buffer : _buffers) {
            if (!createBuffer(widthPx, heightPx, sRGB, *driver, &buffer, error)) {
                clearBuffers(true);
                return false;
            }
        }
        _width = widthPx;
        _height = heightPx;
        if (first) {
            // Transparent, instead of an unset texture, until Rive's first frame.
            show(0);
        }
        return true;
    }

    bool createBuffer(int widthPx, int heightPx, bool sRGB, VRODriverOpenGL &driver,
                      Buffer *buffer, std::string *error) {
        NSDictionary *attributes = @{
            (__bridge NSString *) kCVPixelBufferIOSurfacePropertiesKey : @{},
            (__bridge NSString *) kCVPixelBufferMetalCompatibilityKey : @YES,
            (__bridge NSString *) kCVPixelBufferOpenGLESCompatibilityKey : @YES
        };
        if (CVPixelBufferCreate(kCFAllocatorDefault, widthPx, heightPx, kCVPixelFormatType_32BGRA,
                                (__bridge CFDictionaryRef) attributes, &buffer->pixels)) {
            *error = "could not allocate a pixel buffer";
            return false;
        }
        CVPixelBufferLockBaseAddress(buffer->pixels, 0);
        memset(CVPixelBufferGetBaseAddress(buffer->pixels), 0,
               CVPixelBufferGetBytesPerRow(buffer->pixels) * heightPx);
        CVPixelBufferUnlockBaseAddress(buffer->pixels, 0);

        NSDictionary *usage = @{
            (__bridge NSString *) kCVMetalTextureUsage :
                @(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)
        };
        if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _metalCache, buffer->pixels,
                                                      (__bridge CFDictionaryRef) usage,
                                                      MTLPixelFormatBGRA8Unorm, widthPx, heightPx, 0,
                                                      &buffer->metal) ||
            !CVMetalTextureGetTexture(buffer->metal)) {
            *error = "could not wrap a pixel buffer for Metal";
            return false;
        }
        if (CVOpenGLESTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _glCache, buffer->pixels,
                                                         NULL, GL_TEXTURE_2D,
                                                         sRGB ? GL_SRGB8_ALPHA8 : GL_RGBA,
                                                         widthPx, heightPx, GL_BGRA, GL_UNSIGNED_BYTE,
                                                         0, &buffer->gl)) {
            *error = "could not wrap a pixel buffer for OpenGL ES";
            return false;
        }
        driver.setActiveTextureUnit(GL_TEXTURE0);
        driver.bindTexture(GL_TEXTURE_2D, CVOpenGLESTextureGetName(buffer->gl));
        GL( glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR) );
        GL( glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR) );
        GL( glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE) );
        GL( glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE) );
        return true;
    }
};

} // namespace

std::unique_ptr<VRORiveContentBackend> VRORiveContentBackend::create(std::shared_ptr<VRODriver> driver,
                                                                     int widthPx, int heightPx,
                                                                     const VRORiveContentOptions &options,
                                                                     std::string *error) {
    // The buffers are made by the first render(), which has the GL context.
    (void) widthPx;
    (void) heightPx;
    std::shared_ptr<VRODriverOpenGL> gl = std::dynamic_pointer_cast<VRODriverOpenGL>(driver);
    if (!gl) {
        *error = "the driver is not an OpenGL driver";
        return nullptr;
    }
    id <MTLDevice> device = MTLCreateSystemDefaultDevice();
    std::unique_ptr<VRORiveMetalScene> scene =
        VRORiveMetalScene::create((__bridge void *) device, options, error);
    if (!scene) {
        return nullptr;
    }
    return std::unique_ptr<VRORiveContentBackend>(
        new VRORiveContentBackendOpenGLiOS(gl, device, std::move(scene)));
}

#endif // VIRO_WITH_RIVE && VRO_PLATFORM_IOS && !VRO_METAL
