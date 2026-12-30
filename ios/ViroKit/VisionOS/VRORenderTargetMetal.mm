//
//  VRORenderTargetMetal.mm
//  ViroKit — visionOS
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

#include "VRORenderTargetMetal.h"
#if VRO_METAL

#include "VROTexture.h"
#include "VROTextureSubstrateMetal.h"
#include "VROLog.h"
#include "VROMaterial.h"
#include "VROMetalFrameTimer.h"

//  Ownership: this target owns the MTLTextures it allocates. The VROTexture
//  wrappers handed out by getTexture() only reference them — VROTextureSubstrateMetal
//  deliberately does not release its texture — so releaseTextures() drops the
//  wrappers at the same time it releases the textures. This mirrors the OpenGL
//  target, where clearTextures() / deleteFramebuffers() likewise invalidate any
//  texture a caller is still holding.

VRORenderTargetMetal::VRORenderTargetMetal()
    : VRORenderTarget(VRORenderTargetType::Display, 1)
    , _host(nullptr)
    , _device(nil)
    , _encoder(nil)
    , _depthTexture(nil)
    , _passDescriptor(nil)
    , _displayStencil(nil)
    , _numImages(1)
    , _enableMipmaps(false)
    , _needsDepthStencil(true)
    , _hydrated(true)
    , _imageIndex(0)
    , _cubeFace(0)
    , _mipLevel(0)
    , _displayPassStarted(false)
    , _metalViewport({})
    , _viewportSet(false)
    , _width(1), _height(1) {
}

VRORenderTargetMetal::VRORenderTargetMetal(VRORenderTargetType type,
                                           int numAttachments,
                                           int numImages,
                                           bool enableMipmaps,
                                           bool needsDepthStencil,
                                           id <MTLDevice> device,
                                           VROMetalRenderPassHost *host)
    : VRORenderTarget(type, numAttachments)
    , _host(host)
    , _device(device)
    , _encoder(nil)
    , _depthTexture(nil)
    , _passDescriptor(nil)
    , _displayStencil(nil)
    , _numImages(numImages < 1 ? 1 : numImages)
    , _enableMipmaps(enableMipmaps)
    , _needsDepthStencil(needsDepthStencil)
    , _hydrated(false)
    , _imageIndex(0)
    , _cubeFace(0)
    , _mipLevel(0)
    , _displayPassStarted(false)
    , _metalViewport({})
    , _viewportSet(false)
    , _width(1), _height(1) {
}

VRORenderTargetMetal::~VRORenderTargetMetal() {
    releaseTextures();
    if (_passDescriptor) {
        [_passDescriptor release];
        _passDescriptor = nil;
    }
    [_displayStencil release];
}

// ── Type → Metal format mapping ──────────────────────────────────────────────

bool VRORenderTargetMetal::typeHasColor() const {
    switch (_type) {
        case VRORenderTargetType::DepthTexture:
        case VRORenderTargetType::DepthTextureArray:
        case VRORenderTargetType::DepthTextureRaw:
            return false;
        default:
            return true;
    }
}

bool VRORenderTargetMetal::typeHasDepth() const {
    switch (_type) {
        case VRORenderTargetType::DepthTexture:
        case VRORenderTargetType::DepthTextureArray:
        case VRORenderTargetType::DepthTextureRaw:
            return true;
        default:
            return _needsDepthStencil;
    }
}

MTLPixelFormat VRORenderTargetMetal::colorPixelFormatForType() const {
    switch (_type) {
        case VRORenderTargetType::ColorTextureRG16:
            return MTLPixelFormatRG16Float;
        case VRORenderTargetType::ColorTextureSRGB:
            return MTLPixelFormatBGRA8Unorm_sRGB;
        case VRORenderTargetType::ColorTextureHDR16:
        case VRORenderTargetType::CubeTextureHDR16:
            return MTLPixelFormatRGBA16Float;
        case VRORenderTargetType::ColorTextureHDR32:
        case VRORenderTargetType::CubeTextureHDR32:
            return MTLPixelFormatRGBA32Float;
        default:
            // ColorTexture, CubeTexture, Renderbuffer, Display
            return MTLPixelFormatBGRA8Unorm;
    }
}

MTLTextureType VRORenderTargetMetal::metalTextureType() const {
    switch (_type) {
        case VRORenderTargetType::CubeTexture:
        case VRORenderTargetType::CubeTextureHDR16:
        case VRORenderTargetType::CubeTextureHDR32:
            return MTLTextureTypeCube;
        case VRORenderTargetType::DepthTextureArray:
            return MTLTextureType2DArray;
        default:
            return MTLTextureType2D;
    }
}

// ── Allocation ───────────────────────────────────────────────────────────────

void VRORenderTargetMetal::releaseTextures() {
    for (id <MTLTexture> texture : _colorTextures) {
        [texture release];
    }
    _colorTextures.clear();

    if (_depthTexture) {
        [_depthTexture release];
        _depthTexture = nil;
    }
    _textureWrappers.clear();
    _hydrated = false;
}

bool VRORenderTargetMetal::hydrate() {
    if (isDisplay() || _hydrated) {
        return true;
    }
    if (!_device || _width <= 0 || _height <= 0) {
        return false;
    }

    releaseTextures();

    const MTLTextureType textureType = metalTextureType();

    if (typeHasColor()) {
        for (int i = 0; i < _numAttachments; i++) {
            MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
            descriptor.textureType = textureType;
            descriptor.pixelFormat = colorPixelFormatForType();
            descriptor.width  = _width;
            descriptor.height = _height;
            descriptor.mipmapLevelCount = _enableMipmaps ? 0 : 1;
            descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            descriptor.storageMode = MTLStorageModePrivate;
            if (textureType == MTLTextureType2DArray) {
                descriptor.arrayLength = _numImages;
            }
            if (_enableMipmaps) {
                // A descriptor mipmapLevelCount of 0 is invalid; compute the full chain.
                int levels = 1;
                int dimension = _width > _height ? _width : _height;
                while (dimension > 1) { dimension >>= 1; levels++; }
                descriptor.mipmapLevelCount = levels;
            }

            id <MTLTexture> texture = [_device newTextureWithDescriptor:descriptor];
            [descriptor release];
            if (!texture) {
                pinfo("VRORenderTargetMetal: failed to allocate color attachment %d (%dx%d)",
                      i, _width, _height);
                releaseTextures();
                return false;
            }
            _colorTextures.push_back(texture);
        }
    }

    if (typeHasDepth()) {
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
        descriptor.textureType = (_type == VRORenderTargetType::DepthTextureArray)
                                     ? MTLTextureType2DArray : MTLTextureType2D;
        // A stencil buffer is only allocated for colour targets that asked for
        // depth+stencil. Depth-only targets (shadow maps) skip it so they can be
        // sampled as a plain depth texture.
        const bool wantsStencil = _needsDepthStencil && typeHasColor();
        descriptor.pixelFormat = wantsStencil ? MTLPixelFormatDepth32Float_Stencil8
                                              : MTLPixelFormatDepth32Float;
        descriptor.width  = _width;
        descriptor.height = _height;
        descriptor.mipmapLevelCount = 1;
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor.storageMode = MTLStorageModePrivate;
        if (descriptor.textureType == MTLTextureType2DArray) {
            descriptor.arrayLength = _numImages;
        }

        _depthTexture = [_device newTextureWithDescriptor:descriptor];
        [descriptor release];
        if (!_depthTexture) {
            pinfo("VRORenderTargetMetal: failed to allocate depth attachment (%dx%d)",
                  _width, _height);
            releaseTextures();
            return false;
        }
    }

    // Wrap the attachments so the choreographer can feed them to a later pass.
    // Depth-only targets expose the depth texture as attachment 0, matching how
    // VRORenderTargetOpenGL presents a DepthTexture target.
    if (typeHasColor()) {
        const VROTextureType wrapperType = (metalTextureType() == MTLTextureTypeCube)
                                               ? VROTextureType::TextureCube
                                               : VROTextureType::Texture2D;
        for (id <MTLTexture> texture : _colorTextures) {
            std::unique_ptr<VROTextureSubstrate> substrate(new VROTextureSubstrateMetal(texture));
            _textureWrappers.push_back(std::make_shared<VROTexture>(wrapperType,
                                                                    VROTextureInternalFormat::RGBA8,
                                                                    std::move(substrate)));
        }
    } else if (_depthTexture) {
        std::unique_ptr<VROTextureSubstrate> substrate(new VROTextureSubstrateMetal(_depthTexture));
        // R32F is the single-channel float format used elsewhere for depth maps.
        _textureWrappers.push_back(std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                                                VROTextureInternalFormat::R32F,
                                                                std::move(substrate)));
    }

    _hydrated = true;
    return true;
}

bool VRORenderTargetMetal::getFormats(VROMetalTargetFormats *outFormats) const {
    VROMetalTargetFormats formats;
    if (isDisplay()) {
        if (!_passDescriptor) {
            return false;
        }
        for (int i = 0; colorAttachment(i).texture; i++) {
            id <MTLTexture> texture = colorAttachment(i).texture;
            formats.color = texture.pixelFormat;
            formats.sampleCount = (int)texture.sampleCount;
            formats.colorAttachmentCount++;
        }
        if (id <MTLTexture> depth = _passDescriptor.depthAttachment.texture) {
            formats.depth = depth.pixelFormat;
            formats.sampleCount = (int)depth.sampleCount;
        }
        if (id <MTLTexture> stencil = _passDescriptor.stencilAttachment.texture) {
            formats.stencil = stencil.pixelFormat;
        }
    } else {
        if (_colorTextures.empty() && !_depthTexture) {
            return false;
        }
        formats.colorAttachmentCount = (int)_colorTextures.size();
        if (!_colorTextures.empty()) {
            formats.color = _colorTextures[0].pixelFormat;
        }
        if (_depthTexture) {
            formats.depth = _depthTexture.pixelFormat;
            if (_depthTexture.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
                formats.stencil = _depthTexture.pixelFormat;
            }
        }
    }
    *outFormats = formats;
    return true;
}

MTLRenderPassColorAttachmentDescriptor *VRORenderTargetMetal::colorAttachment(int index) const {
    // Eight is the most any Metal device has.
    return (_passDescriptor && index < 8) ? _passDescriptor.colorAttachments[index] : nil;
}

int VRORenderTargetMetal::mipDimension(int size) const {
    const int scaled = size >> _mipLevel;
    return scaled > 0 ? scaled : 1;
}

void VRORenderTargetMetal::rebuildPassDescriptor(MTLLoadAction loadAction) {
    // The display's descriptor is supplied by the render loop, not built here.
    if (isDisplay()) {
        return;
    }
    if (_passDescriptor) {
        [_passDescriptor release];
        _passDescriptor = nil;
    }
    // renderPassDescriptor returns an autoreleased object; this target outlives the
    // pool, so retain it.
    _passDescriptor = [[MTLRenderPassDescriptor renderPassDescriptor] retain];

    // Binding passes Clear, matching the glClear in VRORenderTargetOpenGL::bind(). An
    // offscreen target holds one frame's work, so preserving it would leave the previous
    // frame underneath: a trail behind anything that moves, and stale depth that rejects
    // fragments.
    for (size_t i = 0; i < _colorTextures.size(); i++) {
        MTLRenderPassColorAttachmentDescriptor *attachment = _passDescriptor.colorAttachments[i];
        attachment.texture = _colorTextures[i];
        attachment.level   = _mipLevel;
        attachment.slice   = (metalTextureType() == MTLTextureTypeCube) ? _cubeFace : _imageIndex;
        attachment.loadAction  = loadAction;
        attachment.storeAction = MTLStoreActionStore;
        attachment.clearColor  = MTLClearColorMake(_clearColor.x, _clearColor.y,
                                                  _clearColor.z, _clearColor.w);
    }

    if (_depthTexture) {
        MTLRenderPassDepthAttachmentDescriptor *depth = _passDescriptor.depthAttachment;
        depth.texture     = _depthTexture;
        depth.slice       = (_type == VRORenderTargetType::DepthTextureArray) ? _imageIndex : 0;
        depth.loadAction  = loadAction;
        depth.storeAction = MTLStoreActionStore;
        depth.clearDepth  = 1.0;

        if (_depthTexture.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
            MTLRenderPassStencilAttachmentDescriptor *stencil = _passDescriptor.stencilAttachment;
            stencil.texture      = _depthTexture;
            stencil.slice        = depth.slice;
            stencil.loadAction   = loadAction;
            stencil.storeAction  = MTLStoreActionStore;
            stencil.clearStencil = 0;
        }
    }

    // A depth-only target still needs a render area; Metal derives it from the
    // attachments, so nothing more to set here.
}

// ── Viewport ─────────────────────────────────────────────────────────────────

bool VRORenderTargetMetal::setViewport(VROViewport viewport) {
    const int width  = viewport.getWidth();
    const int height = viewport.getHeight();
    const bool sizeChanged = (width != _width || height != _height);

    _width  = width;
    _height = height;
    _metalViewport = { (double)viewport.getX(), (double)viewport.getY(),
                       (double)_width, (double)_height, 0.0, 1.0 };
    _viewportSet = true;

    // Deliberately does NOT touch _encoder.
    //
    // _encoder is a raw id with no ownership — ARC is off in this target, and the encoder
    // belongs to the frame's command buffer, not to us. It is ended by the host
    // (endActiveEncoder) as soon as another target binds, and the host has no way to tell
    // us when that happens. So between the end of our pass and the end of the frame, this
    // pointer is dangling, and anything that dereferences it is a use-after-free.
    //
    // That is exactly what happened on device: the choreographer calls setViewport at the
    // top of every renderEye, and on a stereo display renderEye runs twice per frame. On
    // the second eye it walked every target that had rendered during the first eye and sent
    // setViewport: to each of their dead encoders. The Simulator renders a single view, so
    // setViewport ran once per frame and never touched a stale pointer — the crash could
    // not reproduce there.
    //
    // Nothing is lost by dropping it: bind() applies _metalViewport to every encoder it
    // creates, so a viewport set before a pass is always honoured. Changing the viewport
    // *during* an open pass is the only case this served, and the choreographer never does
    // that — it sets the viewport before any pass of the eye opens.

    // A resize invalidates the attachments, exactly as in OpenGL: the caller is
    // expected to re-hydrate.
    if (sizeChanged && !isDisplay()) {
        releaseTextures();
        return true;
    }
    return false;
}

// A label for the timing report. Types are named after their role in the choreographer so
// a reader can map a line of the report onto a decision — "shadow map" means turn shadows
// down, "hdr colour" means the scene pass itself.
static const char *VROTargetTimingLabel(VRORenderTargetType type, int attachments) {
    switch (type) {
        case VRORenderTargetType::Display:           return "display";
        case VRORenderTargetType::DepthTexture:
        case VRORenderTargetType::DepthTextureArray: return "shadow map";
        case VRORenderTargetType::DepthTextureRaw:   return "scene depth";
        case VRORenderTargetType::ColorTextureHDR16:
        case VRORenderTargetType::ColorTextureHDR32:
            // The scene renders into the multi-attachment HDR target; the single-attachment
            // ones are the post-process ping-pong and the blur.
            return attachments > 1 ? "hdr scene" : "post-process";
        case VRORenderTargetType::CubeTexture:
        case VRORenderTargetType::CubeTextureHDR16:
        case VRORenderTargetType::CubeTextureHDR32:  return "ibl cube";
        default:                                     return "offscreen";
    }
}

// ── Binding ──────────────────────────────────────────────────────────────────

void VRORenderTargetMetal::setDisplayPass(MTLRenderPassDescriptor *descriptor) {
    if (_passDescriptor) {
        [_passDescriptor release];
    }
    _passDescriptor = [descriptor retain];
    _displayPassStarted = false;
    _encoder = nil;
    attachDisplayStencil();
}

// Portals need a stencil buffer, and the drawables have only colour and depth. Its contents
// are needed for one pass, so on a device it never leaves tile memory.
void VRORenderTargetMetal::attachDisplayStencil() {
    id <MTLTexture> depth = _passDescriptor.depthAttachment.texture;
    if (!depth || !colorAttachment(0).texture || _passDescriptor.stencilAttachment.texture) {
        return;
    }
    if (depth.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
        _passDescriptor.stencilAttachment.texture      = depth;
        _passDescriptor.stencilAttachment.slice        = _passDescriptor.depthAttachment.slice;
        _passDescriptor.stencilAttachment.level        = _passDescriptor.depthAttachment.level;
        _passDescriptor.stencilAttachment.loadAction   = MTLLoadActionClear;
        _passDescriptor.stencilAttachment.storeAction  = MTLStoreActionDontCare;
        _passDescriptor.stencilAttachment.clearStencil = 0;
        return;
    }

    id <MTLDevice> device = depth.device;
    if (![device supportsFamily:MTLGPUFamilyApple1]) {
        // Only Apple GPUs take separate depth and stencil textures.
        static bool reported = false;
        if (!reported) {
            reported = true;
            pwarn("Portals drawn straight to the display need a stencil buffer, which this GPU cannot add "
                  "to the drawable's depth texture. Enable HDR to draw them offscreen.");
        }
        return;
    }

    const NSUInteger layers = _passDescriptor.renderTargetArrayLength;
    const MTLTextureType type = depth.sampleCount > 1
        ? (layers > 0 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample)
        : (layers > 0 ? MTLTextureType2DArray : MTLTextureType2D);
    if (!_displayStencil || _displayStencil.width != depth.width || _displayStencil.height != depth.height ||
        _displayStencil.textureType != type || _displayStencil.sampleCount != depth.sampleCount ||
        _displayStencil.arrayLength != MAX(layers, (NSUInteger)1)) {

        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
        descriptor.textureType = type;
        descriptor.pixelFormat = MTLPixelFormatStencil8;
        descriptor.width  = depth.width;
        descriptor.height = depth.height;
        descriptor.sampleCount = depth.sampleCount;
        descriptor.arrayLength = MAX(layers, (NSUInteger)1);
        descriptor.usage = MTLTextureUsageRenderTarget;
#if TARGET_OS_SIMULATOR
        descriptor.storageMode = MTLStorageModePrivate;
#else
        descriptor.storageMode = MTLStorageModeMemoryless;
#endif
        [_displayStencil release];
        _displayStencil = [device newTextureWithDescriptor:descriptor];
        [descriptor release];
        if (!_displayStencil) {
            pwarn("Could not allocate the display's stencil buffer (%dx%d)", (int)depth.width, (int)depth.height);
            return;
        }
    }
    _passDescriptor.stencilAttachment.texture      = _displayStencil;
    _passDescriptor.stencilAttachment.loadAction   = MTLLoadActionClear;
    _passDescriptor.stencilAttachment.storeAction  = MTLStoreActionDontCare;
    _passDescriptor.stencilAttachment.clearStencil = 0;
}

void VRORenderTargetMetal::endDisplayPass() {
    if (_host) {
        _host->endActiveEncoder();
    }
    _encoder = nil;
    _displayPassStarted = false;
    if (_passDescriptor) {
        [_passDescriptor release];
        _passDescriptor = nil;
    }
}

void VRORenderTargetMetal::bind() {
    beginPass(MTLLoadActionClear);
}

void VRORenderTargetMetal::resume() {
    beginPass(MTLLoadActionLoad);
}

// Attachments that were not stored cannot be read back; they start again from the clear.
static MTLLoadAction reloadAction(MTLRenderPassAttachmentDescriptor *attachment) {
    return attachment.storeAction == MTLStoreActionDontCare ? MTLLoadActionClear : MTLLoadActionLoad;
}

void VRORenderTargetMetal::beginPass(MTLLoadAction loadAction) {
    if (!_host) {
        pinfo("VRORenderTargetMetal: cannot bind — no render-pass host");
        return;
    }
    id <MTLCommandBuffer> commandBuffer = _host->getFrameCommandBuffer();
    if (!commandBuffer) {
        pinfo("VRORenderTargetMetal: bind() outside a frame — no command buffer");
        return;
    }

    if (isDisplay()) {
        if (!_passDescriptor) {
            pinfo("VRORenderTargetMetal: display bind() with no pass descriptor for this eye");
            return;
        }
        if (_displayPassStarted) {
            // Reopening after an offscreen detour: keep what was already drawn.
            // CompositorServices requires stored depth for late-stage reprojection,
            // so the store actions stay as the render loop set them.
            for (int i = 0; colorAttachment(i).texture; i++) {
                colorAttachment(i).loadAction = MTLLoadActionLoad;
            }
            _passDescriptor.depthAttachment.loadAction   = reloadAction(_passDescriptor.depthAttachment);
            _passDescriptor.stencilAttachment.loadAction = reloadAction(_passDescriptor.stencilAttachment);
        }
    } else {
        if (!_hydrated && !hydrate()) {
            // What is drawn for this target must not land in the previous one.
            _host->endActiveEncoder();
            return;
        }
        rebuildPassDescriptor(loadAction);
    }

    // Metal allows one render command encoder per command buffer at a time.
    _host->endActiveEncoder();

    // Timestamp sampling has to be attached to the descriptor before the encoder is created.
    if (VROMetalFrameTimer *timer = _host->getFrameTimer()) {
        timer->beginPass(_passDescriptor,
                         VROTargetTimingLabel(_type, (int)_colorTextures.size()));
    }

    id <MTLRenderCommandEncoder> encoder =
        [commandBuffer renderCommandEncoderWithDescriptor:_passDescriptor];
    if (!encoder) {
        pinfo("VRORenderTargetMetal: failed to create render command encoder");
        return;
    }

    if (isDisplay()) {
        _displayPassStarted = true;
    } else {
        _attachmentSelectionDirty = false;
    }

    _encoder = encoder;
    if (_viewportSet) {
        MTLViewport viewport = _metalViewport;
        if (_mipLevel > 0) {
            viewport.width  = mipDimension(_width);
            viewport.height = mipDimension(_height);
        }
        [encoder setViewport:viewport];
    }
    _host->onRenderTargetEncoderBegan(encoder);
    if (loadAction == MTLLoadActionClear) {
        resetStateForNewPass();
    }
}

// What VRORenderTargetOpenGL::bind() resets, so a pass does not start with the masks or
// the stencil function that the previous one left behind.
void VRORenderTargetMetal::resetStateForNewPass() {
    if (std::shared_ptr<VRODriver> driver = _host->getRenderPassDriver()) {
        driver->setDepthWritingEnabled(true);
        driver->setRenderTargetColorWritingMask(VROColorMaskAll);
    }
    for (VROMetalStencilFace *face : { &_stencil.front, &_stencil.back }) {
        face->compare   = MTLCompareFunctionAlways;
        face->reference = 0xFF;
        face->readMask  = 0xFF;
        face->writeMask = 0xFF;
    }
}

void VRORenderTargetMetal::bindRead() {
    // Metal samples a target's texture directly; there is no read-framebuffer
    // binding to make. getTexture() is the read path.
}

void VRORenderTargetMetal::invalidate() {
    // Deliberately a no-op on Metal.
    //
    // In OpenGL this says "you need not preserve these buffers", and the choreographer
    // calls it on the target it is unbinding — after that pass has already been issued.
    // Metal decides the store action when the encoder is created, so honouring the call
    // at this point can only affect the *next* pass on this target, which is exactly
    // wrong: it would discard the HDR colour that the tone-mapping pass is about to
    // sample. Storing costs bandwidth; discarding costs the image.
}

// ── Blits ────────────────────────────────────────────────────────────────────
//
// Colour and depth are copied by drawing, because a blit encoder can neither flip nor
// change format, and both are asked of it: recordings are flipped, and the scene depth goes
// from Depth32Float_Stencil8 into Depth32Float. The pass the renderer had open is reopened
// afterwards.

void VRORenderTargetMetal::blitColor(std::shared_ptr<VRORenderTarget> destination, bool flipY,
                                     std::shared_ptr<VRODriver> driver) {
    std::shared_ptr<VRORenderTargetMetal> target = std::dynamic_pointer_cast<VRORenderTargetMetal>(destination);
    if (!_host || !target || _colorTextures.empty()) {
        pwarn("blitColor needs an offscreen source and a Metal destination");
        return;
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (target->isDisplay()) {
        pass.colorAttachments[0] = target->colorAttachment(0);
    } else if (target->hydrate() && !target->_colorTextures.empty()) {
        pass.colorAttachments[0].texture = target->_colorTextures[0];
    }
    if (!pass.colorAttachments[0].texture) {
        pwarn("blitColor: the destination has no colour attachment");
        return;
    }
    pass.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    _host->copyByDrawing(_colorTextures[0], pass, flipY);
}

void VRORenderTargetMetal::blitDepth(std::shared_ptr<VRORenderTarget> destination) {
    std::shared_ptr<VRORenderTargetMetal> target = std::dynamic_pointer_cast<VRORenderTargetMetal>(destination);
    if (!_host || !target || !_depthTexture || target->isDisplay() ||
        !target->hydrate() || !target->_depthTexture) {
        pwarn("blitDepth needs offscreen targets with depth attachments");
        return;
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture     = target->_depthTexture;
    pass.depthAttachment.loadAction  = MTLLoadActionDontCare;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    if (target->_depthTexture.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
        pass.stencilAttachment.texture     = target->_depthTexture;
        pass.stencilAttachment.loadAction  = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    _host->copyByDrawing(_depthTexture, pass, false);
}

void VRORenderTargetMetal::blitStencil(std::shared_ptr<VRORenderTarget> destination, bool flipY,
                                       std::shared_ptr<VRODriver> driver) {
    std::shared_ptr<VRORenderTargetMetal> target = std::dynamic_pointer_cast<VRORenderTargetMetal>(destination);
    const MTLPixelFormat combined = MTLPixelFormatDepth32Float_Stencil8;
    if (!_host || !target || target->isDisplay() || flipY ||
        !_depthTexture || _depthTexture.pixelFormat != combined ||
        !target->hydrate() || !target->_depthTexture || target->_depthTexture.pixelFormat != combined ||
        target->_width != _width || target->_height != _height) {
        // The display's stencil exists only in tile memory while its pass is open, and a
        // fragment shader cannot write stencil on every device, so these cannot be done.
        pwarn("blitStencil supports only unflipped copies between offscreen targets of the same size");
        return;
    }

    // Through a buffer, because a texture-to-texture copy would take the depth along.
    id <MTLCommandBuffer> commandBuffer = _host->getFrameCommandBuffer();
    if (!commandBuffer) {
        pwarn("blitStencil outside a frame");
        return;
    }
    const NSUInteger bytes = (NSUInteger)_width * (NSUInteger)_height;
    id <MTLBuffer> stencil = [_device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    if (!stencil) {
        pwarn("blitStencil: out of memory");
        return;
    }
    const MTLSize size = MTLSizeMake(_width, _height, 1);
    const bool interrupted = _host->hasOpenEncoder();
    _host->endActiveEncoder();
    id <MTLBlitCommandEncoder> blit = [commandBuffer blitCommandEncoder];
    [blit copyFromTexture:_depthTexture sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                 toBuffer:stencil destinationOffset:0
   destinationBytesPerRow:_width destinationBytesPerImage:bytes
                  options:MTLBlitOptionStencilFromDepthStencil];
    [blit copyFromBuffer:stencil sourceOffset:0
       sourceBytesPerRow:_width sourceBytesPerImage:bytes sourceSize:size
               toTexture:target->_depthTexture destinationSlice:0 destinationLevel:0
       destinationOrigin:MTLOriginMake(0, 0, 0)
                 options:MTLBlitOptionStencilFromDepthStencil];
    [blit endEncoding];
    [stencil release];   // The command buffer keeps it until the copy has run.
    if (interrupted) {
        _host->resumeBoundTarget();
    }
}

// ── Framebuffer lifecycle ────────────────────────────────────────────────────

void VRORenderTargetMetal::deleteFramebuffers() {
    releaseTextures();
    if (_passDescriptor) {
        [_passDescriptor release];
        _passDescriptor = nil;
    }
}

bool VRORenderTargetMetal::restoreFramebuffers() {
    return hydrate();
}

// ── Texture attachments ──────────────────────────────────────────────────────

id <MTLTexture> VRORenderTargetMetal::getMetalTexture(int attachment) const {
    if (attachment < 0 || attachment >= (int)_colorTextures.size()) {
        return nil;
    }
    return _colorTextures[attachment];
}

bool VRORenderTargetMetal::hasTextureAttached(int attachment) {
    if (!typeHasColor()) {
        return _depthTexture != nil;
    }
    return attachment >= 0 && attachment < (int)_colorTextures.size()
           && _colorTextures[attachment] != nil;
}

void VRORenderTargetMetal::clearTextures() {
    releaseTextures();
}

bool VRORenderTargetMetal::attachNewTextures() {
    releaseTextures();
    return hydrate();
}

void VRORenderTargetMetal::setTextureImageIndex(int index, int attachment) {
    if (_imageIndex != index) {
        _imageIndex = index;
        _attachmentSelectionDirty = true;
    }
}

void VRORenderTargetMetal::setTextureCubeFace(int face, int mipLevel, int attachmentIndex) {
    if (_cubeFace != face || _mipLevel != mipLevel) {
        _cubeFace = face;
        _mipLevel = mipLevel;
        _attachmentSelectionDirty = true;
    }
}

void VRORenderTargetMetal::setMipLevel(int mipLevel, int attachmentIndex) {
    if (_mipLevel != mipLevel) {
        _mipLevel = mipLevel;
        _attachmentSelectionDirty = true;
    }
}

void VRORenderTargetMetal::attachTexture(std::shared_ptr<VROTexture> texture, int attachment) {
    if (!texture || attachment < 0) {
        return;
    }
    // Adopt the caller's texture as the attachment. Only substrates backed by a
    // Metal texture can be rendered into.
    if (!_host) {
        pinfo("VRORenderTargetMetal: attachTexture ignored — no render-pass host");
        return;
    }
    std::shared_ptr<VRODriver> driver = _host->getRenderPassDriver();
    if (!driver) {
        pinfo("VRORenderTargetMetal: attachTexture ignored — no driver");
        return;
    }
    VROTextureSubstrate *substrate = texture->getSubstrate(0, driver, true);
    VROTextureSubstrateMetal *metalSubstrate = dynamic_cast<VROTextureSubstrateMetal *>(substrate);
    if (!metalSubstrate || !metalSubstrate->getTexture()) {
        pwarn("VRORenderTargetMetal: attachTexture ignored — the texture has no Metal storage");
        return;
    }
    // Allocate the attachments this texture does not replace, the depth buffer above all.
    if (!_viewportSet) {
        _width  = (int)metalSubstrate->getTexture().width;
        _height = (int)metalSubstrate->getTexture().height;
        _metalViewport = { 0.0, 0.0, (double)_width, (double)_height, 0.0, 1.0 };
        _viewportSet = true;
    }
    if (!hydrate()) {
        return;
    }
    if ((int)_colorTextures.size() <= attachment) {
        _colorTextures.resize(attachment + 1, nil);
    }
    if ((int)_textureWrappers.size() <= attachment) {
        _textureWrappers.resize(attachment + 1);
    }
    // The caller keeps ownership of an attached texture, so retain our reference
    // and release whatever occupied the slot.
    [_colorTextures[attachment] release];
    _colorTextures[attachment] = [metalSubstrate->getTexture() retain];
    _textureWrappers[attachment] = texture;
    _attachmentSelectionDirty = true;
}

const std::shared_ptr<VROTexture> VRORenderTargetMetal::getTexture(int attachment) const {
    if (attachment < 0 || attachment >= (int)_textureWrappers.size()) {
        return nullptr;
    }
    return _textureWrappers[attachment];
}

// ── Clears ───────────────────────────────────────────────────────────────────

// Nothing to do: binding already cleared, and Metal cannot clear inside a pass.
void VRORenderTargetMetal::clearColor() {
}

void VRORenderTargetMetal::clearDepth() {
}

void VRORenderTargetMetal::clearStencil() {
}

void VRORenderTargetMetal::clearDepthAndColor() {
}

// ── Stencil ──────────────────────────────────────────────────────────────────
//
// The same operations and masks as VRORenderTargetOpenGL. Portals use the lower four bits.

static const uint32_t kPortalStencilMask = 0x0F;

static MTLCompareFunction toMetal(VROStencilFunc func) {
    switch (func) {
        case VROStencilFunc::Never:          return MTLCompareFunctionNever;
        case VROStencilFunc::Less:           return MTLCompareFunctionLess;
        case VROStencilFunc::LessOrEqual:    return MTLCompareFunctionLessEqual;
        case VROStencilFunc::Greater:        return MTLCompareFunctionGreater;
        case VROStencilFunc::GreaterOrEqual: return MTLCompareFunctionGreaterEqual;
        case VROStencilFunc::Equal:          return MTLCompareFunctionEqual;
        case VROStencilFunc::NotEqual:       return MTLCompareFunctionNotEqual;
        case VROStencilFunc::Always:         return MTLCompareFunctionAlways;
    }
    return MTLCompareFunctionAlways;
}

template <typename Change>
void VRORenderTargetMetal::changeStencil(VROFace face, Change change) {
    if (face != VROFace::Back) {
        change(_stencil.front);
    }
    if (face != VROFace::Front) {
        change(_stencil.back);
    }
    if (std::shared_ptr<VRODriver> driver = _host ? _host->getRenderPassDriver() : nullptr) {
        driver->setStencilTestEnabled(true);
    }
}

void VRORenderTargetMetal::enablePortalStencilWriting(VROFace face) {
    changeStencil(face, [](VROMetalStencilFace &state) {
        state.passOperation = MTLStencilOperationIncrementClamp;
        state.writeMask = kPortalStencilMask;
    });
}

void VRORenderTargetMetal::enablePortalStencilRemoval(VROFace face) {
    changeStencil(face, [](VROMetalStencilFace &state) {
        state.passOperation = MTLStencilOperationDecrementClamp;
        state.writeMask = kPortalStencilMask;
    });
}

void VRORenderTargetMetal::disablePortalStencilWriting(VROFace face) {
    changeStencil(face, [](VROMetalStencilFace &state) {
        state.passOperation = MTLStencilOperationKeep;
    });
}

void VRORenderTargetMetal::setPortalStencilPassFunction(VROFace face, VROStencilFunc func, int ref) {
    changeStencil(face, [func, ref](VROMetalStencilFace &state) {
        state.compare   = toMetal(func);
        // The upper bits stay set, as on OpenGL; the read mask leaves them out of the test.
        state.reference = 0xF0 | (kPortalStencilMask & ref);
        state.readMask  = kPortalStencilMask;
    });
}

#endif  // VRO_METAL
