//
//  VRORivePanelScene.cpp
//  ViroRenderer
//
//  Compiled through viro_rive_sources() with the flags the rive archives use.
//  rive-runtime pin: android/rive/RIVE_RUNTIME_COMMIT (8b3ca41b).
//
//  Render target: FramebufferRenderTargetGL on the window surface's
//  framebuffer 0 (render_target_gl.hpp:188), the target rive-runtime provides
//  for a framebuffer the client cannot read or modify. When the device has
//  EXT_shader_pixel_local_storage Rive draws straight into FBO 0; otherwise it
//  renders into an internal texture and blits back at the end of the pass
//  (allocateOffscreenTargetTexture, render_target_gl.cpp:327), which is the
//  same cost as doing that blit ourselves.
//  Alternative for the window, not taken: a TextureRenderTargetGL on a texture
//  we own plus one blit/draw to FBO 0. It always pays the blit. Pick by
//  measuring both on Quest 3 and PICO 4 Ultra (Rive frame time and GPU time
//  per frame).
//
//  Texture-ring mode (route B2) renders into the ring texture itself through
//  TextureRenderTargetGL (render_target_gl.hpp:113), which the client owns
//  and Rive only attaches; rows stay bottom-up (its default).
//
//  GL state: this context belongs to the panel worker alone; nothing else
//  issues GL on it, so RenderContextGLImpl::invalidateGLState() and
//  unbindGLInternalResources() (render_context_gl_impl.hpp:79,88) are not
//  needed between frames. If anything ever draws on this context besides
//  Rive, call unbindGLInternalResources() before it and invalidateGLState()
//  after it.
//

#include "VRORivePanelScene.h"

#include "VRORivePanelPlayer.h"

#include "rive/renderer/gl/render_context_gl_impl.hpp"
#include "rive/renderer/gl/render_target_gl.hpp"
#include "rive/renderer/render_context.hpp"
#include "rive/renderer/rive_renderer.hpp"

#include <android/log.h>

#define RIVE_PANEL_LOG_TAG "ViroRivePanel"

namespace {

const char *interlockModeName(rive::gpu::InterlockMode mode) {
    switch (mode) {
        case rive::gpu::InterlockMode::rasterOrdering: return "rasterOrdering";
        case rive::gpu::InterlockMode::atomics: return "atomics";
        case rive::gpu::InterlockMode::clockwise: return "clockwise";
        case rive::gpu::InterlockMode::clockwiseAtomic: return "clockwiseAtomic";
        case rive::gpu::InterlockMode::depthStencil: return "depthStencil";
    }
    return "unknown";
}

const char *glString(GLenum name) {
    const GLubyte *value = glGetString(name);
    return value != nullptr ? reinterpret_cast<const char *>(value) : "?";
}

// Logs, once per render context, the mode rive-runtime will draw this panel
// in. render() leaves msaaSampleCount, clockwiseFillOverride and
// disableRasterOrdering at their defaults in every FrameDescriptor, so
// RenderContext::selectInterlockMode (render_context.hpp:159) on a default
// descriptor returns the mode beginFrame picks for every frame
// (render_context.cpp:395 and :461). depthStencil chosen without MSAA is
// drawn with 4x MSAA (render_context.cpp:462-478). On Android the GL backend
// offers rasterOrdering only through EXT_shader_pixel_local_storage plus
// framebuffer fetch, and not on PowerVR drivers 1.15 and later
// (render_context_gl_impl.cpp:4025-4043, pls_impl_ext_native.cpp:88).
void logRenderMode(rive::gpu::RenderContext *context, const void *scene) {
    const rive::gpu::RenderContext::FrameDescriptor frame;
    const rive::gpu::InterlockMode mode = context->selectInterlockMode(frame);
    const int msaa = mode == rive::gpu::InterlockMode::depthStencil ? 4 : 0;
    const rive::gpu::PlatformFeatures &features = context->platformFeatures();
    const GLCapabilities &caps =
        context->static_impl_cast<rive::gpu::RenderContextGLImpl>()->capabilities();
    __android_log_print(
        ANDROID_LOG_INFO, RIVE_PANEL_LOG_TAG,
        "render mode scene=%p interlock=%s msaa=%d "
        "supports=rasterOrdering:%d,atomics:%d,clockwise:%d,clockwiseAtomic:%d "
        "ext=pls:%d,pls2:%d,fbfetchEXT:%d,fbfetchARM:%d "
        "GL_RENDERER=\"%s\" GL_VERSION=\"%s\"",
        scene, interlockModeName(mode), msaa, features.supportsRasterOrderingMode ? 1 : 0,
        features.supportsAtomicMode ? 1 : 0, features.supportsClockwiseMode ? 1 : 0,
        features.supportsClockwiseAtomicMode ? 1 : 0, caps.EXT_shader_pixel_local_storage ? 1 : 0,
        caps.EXT_shader_pixel_local_storage2 ? 1 : 0, caps.EXT_shader_framebuffer_fetch ? 1 : 0,
        caps.ARM_shader_framebuffer_fetch ? 1 : 0, glString(GL_RENDERER), glString(GL_VERSION));
}

} // namespace

struct VRORivePanelScene::State {
    // Declared first, destroyed last: every rive object below may hold GPU
    // resources from this context.
    std::unique_ptr<rive::gpu::RenderContext> context;
    rive::rcp<rive::gpu::FramebufferRenderTargetGL> target;
    int targetWidth = 0;
    int targetHeight = 0;
    rive::rcp<rive::gpu::TextureRenderTargetGL> textureTarget;

    VRORivePanelPlayer player;

    uint64_t frameNumber = 0;
};

std::unique_ptr<VRORivePanelScene> VRORivePanelScene::create(std::string *error) {
    std::unique_ptr<State> state(new State());
    state->context = rive::gpu::RenderContextGLImpl::MakeContext();
    if (state->context == nullptr) {
        *error = "RenderContextGLImpl::MakeContext failed (GLES 3.0 or required "
                 "extensions missing)";
        return nullptr;
    }
    logRenderMode(state->context.get(), state.get());
    return std::unique_ptr<VRORivePanelScene>(new VRORivePanelScene(std::move(state)));
}

VRORivePanelScene::VRORivePanelScene(std::unique_ptr<State> state) : _state(std::move(state)) {}

VRORivePanelScene::~VRORivePanelScene() = default;

bool VRORivePanelScene::load(const uint8_t *bytes, size_t length, const std::string &artboard,
                             const std::string &stateMachine, std::string *error) {
    // The render context is the factory, so paths, paints and fonts are
    // created as GPU-backed objects of this context.
    return _state->player.load(_state->context.get(), bytes, length, artboard, stateMachine, error);
}

bool VRORivePanelScene::selectArtboard(const std::string &artboard, const std::string &stateMachine,
                                       std::string *error) {
    return _state->player.selectArtboard(artboard, stateMachine, error);
}

bool VRORivePanelScene::selectStateMachine(const std::string &stateMachine, std::string *error) {
    return _state->player.selectStateMachine(stateMachine, error);
}

bool VRORivePanelScene::hasFile() const { return _state->player.hasFile(); }

bool VRORivePanelScene::hasArtboard() const { return _state->player.hasArtboard(); }

VRORiveRect VRORivePanelScene::artboardBounds() const { return _state->player.artboardBounds(); }

bool VRORivePanelScene::setNumber(const std::string &path, float value, std::string *error) {
    return _state->player.setNumber(path, value, error);
}

bool VRORivePanelScene::setBoolean(const std::string &path, bool value, std::string *error) {
    return _state->player.setBoolean(path, value, error);
}

bool VRORivePanelScene::setString(const std::string &path, const std::string &value,
                                  std::string *error) {
    return _state->player.setString(path, value, error);
}

bool VRORivePanelScene::fireTrigger(const std::string &path, std::string *error) {
    return _state->player.fireTrigger(path, error);
}

void VRORivePanelScene::pointer(VRORivePointerAction action, float artboardX, float artboardY,
                                int pointerId) {
    _state->player.pointer(action, artboardX, artboardY, pointerId);
}

bool VRORivePanelScene::advance(float elapsedSeconds) {
    return _state->player.advance(elapsedSeconds);
}

void VRORivePanelScene::releaseRenderTarget() {
    _state->target = nullptr;
    _state->textureTarget = nullptr;
    _state->targetWidth = 0;
    _state->targetHeight = 0;
}

bool VRORivePanelScene::render(int widthPx, int heightPx, const VRORiveAffine &artboardToPanel,
                               float cornerRadiusPx, uint32_t backgroundColor,
                               uint32_t targetTexture, std::string *error) {
    State &s = *_state;
    rive::gpu::RenderTarget *renderTarget = nullptr;
    if (targetTexture != 0) {
        if (s.textureTarget == nullptr || s.textureTarget->width() != uint32_t(widthPx) ||
            s.textureTarget->height() != uint32_t(heightPx)) {
            s.textureTarget = rive::make_rcp<rive::gpu::TextureRenderTargetGL>(uint32_t(widthPx),
                                                                              uint32_t(heightPx));
        }
        // Cheap when unchanged; re-attaches the FBO lazily when the slot moves.
        if (s.textureTarget->externalTextureID() != targetTexture) {
            s.textureTarget->setTargetTexture(targetTexture);
        }
        renderTarget = s.textureTarget.get();
    } else if (s.target == nullptr || s.targetWidth != widthPx || s.targetHeight != heightPx) {
        GLint samples = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glGetIntegerv(GL_SAMPLES, &samples);
        s.target = rive::make_rcp<rive::gpu::FramebufferRenderTargetGL>(
            uint32_t(widthPx), uint32_t(heightPx), 0u, uint32_t(samples > 0 ? samples : 0));
        s.targetWidth = widthPx;
        s.targetHeight = heightPx;
    }
    if (renderTarget == nullptr) renderTarget = s.target.get();

    rive::gpu::RenderContext::FrameDescriptor frame;
    frame.renderTargetWidth = uint32_t(widthPx);
    frame.renderTargetHeight = uint32_t(heightPx);
    frame.loadAction = rive::gpu::LoadAction::clear;
    frame.clearColor = 0x00000000u; // Transparent; corners stay transparent.
    s.context->beginFrame(frame);
    {
        rive::RiveRenderer renderer(s.context.get());
        s.player.draw(s.context.get(), &renderer, widthPx, heightPx, artboardToPanel,
                      cornerRadiusPx, backgroundColor);
    }
    rive::gpu::RenderContext::FlushResources flush;
    flush.renderTarget = renderTarget;
    // GL syncs buffer reuse itself; frame numbers only drive Rive's resource
    // purgatory (gpu_resource.cpp).
    flush.currentFrameNumber = ++s.frameNumber;
    flush.safeFrameNumber = s.frameNumber - 1;
    s.context->flush(flush);

    const GLenum glError = glGetError();
    if (glError == GL_OUT_OF_MEMORY) {
        *error = "GL_OUT_OF_MEMORY during Rive flush";
        return false;
    }
    if (glError != GL_NO_ERROR) {
        __android_log_print(ANDROID_LOG_WARN, RIVE_PANEL_LOG_TAG, "GL error 0x%x after Rive flush",
                            glError);
    }
    return true;
}
