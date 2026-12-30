//
//  VRORenderTargetMetal.h
//  ViroKit — visionOS
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
//  VRORenderTarget for Metal / CompositorServices.
//
//  Two shapes share this class:
//
//  • The *display* target, returned by VRODriverVisionOS::getDisplay(). Its encoder
//    is created by the Swift render loop (ViroImmersiveRenderer) from the
//    CompositorServices drawable and pushed in via setEncoder(). This target owns
//    no textures.
//
//  • *Offscreen* targets, returned by VRODriverVisionOS::newRenderTarget(). These
//    own their colour / depth MTLTextures and build their own
//    MTLRenderPassDescriptor. bind() ends whatever encoder is in flight and begins
//    a new one against those textures, so the choreographer's render-to-texture
//    passes (bloom, shadows, tone mapping, IBL) work the way they do on OpenGL.
//
//  Binding clears, as VRORenderTargetOpenGL::bind() does: Metal clears when a pass
//  begins (loadAction = Clear), so clearColor(), clearDepth() and clearStencil() have
//  nothing left to do. A pass that was interrupted is reopened with resume(), which keeps
//  what was drawn.

#ifndef VRORenderTargetMetal_h
#define VRORenderTargetMetal_h

#include "VRODefines.h"
#if VRO_METAL

#include "VRORenderTarget.h"
#include "VROViewport.h"
#include "VROMetalRenderPassHost.h"
#include "VROMetalRasterState.h"
#include <Metal/Metal.h>
#include <vector>
#include <memory>

class VROTexture;

class VRORenderTargetMetal : public VRORenderTarget {
public:

    /*
     Display target. Owns no textures; its encoder arrives from the Swift render
     loop via setEncoder().
     */
    VRORenderTargetMetal();

    /*
     Offscreen target. Allocates its own textures on hydrate().
     */
    VRORenderTargetMetal(VRORenderTargetType type,
                         int numAttachments,
                         int numImages,
                         bool enableMipmaps,
                         bool needsDepthStencil,
                         id <MTLDevice> device,
                         VROMetalRenderPassHost *host);

    virtual ~VRORenderTargetMetal();

    // ── Display-target encoder plumbing ──────────────────────────────────────

    /*
     Hand the display target the render pass describing this eye's drawable
     textures. The target opens its own encoder from the frame's command buffer
     when bind() is called, which is what lets an offscreen pass interleave: Metal
     allows one encoder per command buffer, so a detour has to end the display
     encoder and reopen it afterwards with a Load action.
     */
    void setDisplayPass(MTLRenderPassDescriptor *descriptor);

    /*
     Finish this eye. Ends the display encoder if one is open and forgets the
     descriptor, so the next eye starts with a Clear.
     */
    void endDisplayPass();

    id <MTLRenderCommandEncoder> getEncoder() const { return _encoder; }

    /*
     The display target is constructed before the driver finishes building, so its
     host is attached afterwards rather than passed to the constructor.
     */
    void setRenderPassHost(VROMetalRenderPassHost *host) { _host = host; }

    /*
     The colour texture backing attachment 0, or nil for the display target.
     Used by the Metal post-process to sample a target it did not create.
     */
    id <MTLTexture> getMetalTexture(int attachment) const;
    id <MTLTexture> getMetalDepthTexture() const { return _depthTexture; }

    /*
     The attachments a pipeline drawing into this target has to declare. Returns false
     while the target has none: the display between passes, or an offscreen target that is
     not hydrated.
     */
    bool getFormats(VROMetalTargetFormats *outFormats) const;

    /*
     Open a new encoder on this target without clearing it, after something else needed
     the command buffer in the middle of its pass.
     */
    void resume();

    bool isDisplay() const { return _type == VRORenderTargetType::Display; }

    /*
     True when the face / slice / mip this target writes to has changed since it was last
     bound, so the driver knows a rebind is needed even though the target itself is
     already the bound one. Rendering the six faces of a cubemap is exactly that case.
     */
    bool needsRebind() const { return _attachmentSelectionDirty; }

    // ── VRORenderTarget ──────────────────────────────────────────────────────

    bool setViewport(VROViewport viewport) override;
    bool hydrate() override;
    int  getWidth()  const override { return _width;  }
    int  getHeight() const override { return _height; }

    void bind()     override;
    void bindRead() override;
    void invalidate() override;

    void blitColor(std::shared_ptr<VRORenderTarget> destination, bool flipY,
                   std::shared_ptr<VRODriver> driver) override;
    void blitStencil(std::shared_ptr<VRORenderTarget> destination, bool flipY,
                     std::shared_ptr<VRODriver> driver) override;
    void blitDepth(std::shared_ptr<VRORenderTarget> destination) override;

    void deleteFramebuffers()  override;
    bool restoreFramebuffers() override;

    bool hasTextureAttached(int attachment) override;
    void clearTextures() override;
    bool attachNewTextures() override;
    void setTextureImageIndex(int index, int attachment) override;
    void setTextureCubeFace(int face, int mipLevel, int attachmentIndex) override;
    void setMipLevel(int mipLevel, int attachmentIndex) override;
    void attachTexture(std::shared_ptr<VROTexture> texture, int attachment) override;
    const std::shared_ptr<VROTexture> getTexture(int attachment) const override;

    void clearStencil() override;
    void clearDepth()   override;
    void clearColor()   override;
    void clearDepthAndColor() override;

    void enablePortalStencilWriting(VROFace face) override;
    void enablePortalStencilRemoval(VROFace face) override;
    void disablePortalStencilWriting(VROFace face) override;
    void setPortalStencilPassFunction(VROFace face, VROStencilFunc func, int ref) override;

    /*
     The stencil state set by the calls above. Metal bakes it into MTLDepthStencilState
     objects, so it is recorded here and VRODriverMetal::applyRasterState uses it for each
     draw.
     */
    const VROMetalStencilState &getStencilState() const { return _stencil; }

private:

    MTLPixelFormat colorPixelFormatForType() const;
    bool           typeHasColor() const;
    bool           typeHasDepth() const;
    MTLTextureType metalTextureType() const;
    void           rebuildPassDescriptor(MTLLoadAction loadAction);
    void           beginPass(MTLLoadAction loadAction);
    void           resetStateForNewPass();
    int            mipDimension(int size) const;
    void           attachDisplayStencil();
    template <typename Change>
    void           changeStencil(VROFace face, Change change);
    MTLRenderPassColorAttachmentDescriptor *colorAttachment(int index) const;
    void           releaseTextures();

    VROMetalRenderPassHost *_host;
    id <MTLDevice> _device;

    // Display target only: encoder supplied from outside.
    id <MTLRenderCommandEncoder> _encoder;

    // Offscreen targets.
    std::vector<id <MTLTexture>> _colorTextures;
    id <MTLTexture> _depthTexture;
    std::vector<std::shared_ptr<VROTexture>> _textureWrappers;
    MTLRenderPassDescriptor *_passDescriptor;

    // Display target only: stencil for portals. CompositorServices and OpenXR drawables
    // have none.
    id <MTLTexture> _displayStencil;

    int  _numImages;
    bool _enableMipmaps;
    bool _needsDepthStencil;
    bool _hydrated;

    // Which slice / face / mip the next pass writes to.
    int _imageIndex;
    int _cubeFace;
    int _mipLevel;
    bool _attachmentSelectionDirty = false;

    // Display target: has this eye's pass been opened once already? Binding it again
    // after an offscreen detour must keep what was drawn.
    bool _displayPassStarted;

    MTLViewport _metalViewport;
    bool _viewportSet;
    int  _width, _height;

    VROMetalStencilState _stencil;
};

#endif  // VRO_METAL
#endif  // VRORenderTargetMetal_h
