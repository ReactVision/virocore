// VRODriverVisionOS.h
// ViroKit — visionOS
//
// Concrete VRODriver implementation for visionOS / CompositorServices.
//
// Extends VRODriverMetal, which has the device, the raster state and the substrates, with
// what depends on who owns the drawable: render targets and their encoders, post-processing,
// text and sound. VRODriverMetalOpenXR derives from it to run the same renderer on macOS.

#ifndef VRODriverVisionOS_h
#define VRODriverVisionOS_h

#include "VRODefines.h"
#if VRO_METAL

#include "VRODriverMetal.h"
#include "VROMetalRenderPassHost.h"
#include "VROMetalFrameTimer.h"
#include "VRORenderTargetMetal.h"
#include "VROMaterial.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include <memory>
#include <vector>
#include <map>
#include <string>
#include <cstdint>

class VROTypeface;
class VROSoundEngineApple;
class VROMetalPostProcess;

class VRODriverVisionOS : public VRODriverMetal,
                          public VROMetalRenderPassHost,
                          public std::enable_shared_from_this<VRODriverVisionOS> {
public:

    VRODriverVisionOS(id <MTLDevice> device);
    virtual ~VRODriverVisionOS() {
        if (_freetype != nullptr) {
            FT_Done_FreeType(_freetype);
            _freetype = nullptr;
        }
    }

    // ── Frame plumbing ───────────────────────────────────────────────────────
    // The render loop supplies the frame's command buffer before rendering any eye.
    // Every render command encoder — the display pass included — is opened from it
    // by the render target being bound, because Metal permits only one encoder per
    // command buffer at a time and an offscreen pass has to interleave with the
    // display pass.
    void setFrameCommandBuffer(id <MTLCommandBuffer> commandBuffer);

    // Hand the display target this eye's render pass, then end it once the eye is
    // done. beginDisplayPass must precede VRORenderer::renderEye().
    void beginDisplayPass(MTLRenderPassDescriptor *descriptor);
    void endDisplayPass();

    /*
     Install a default scene-lighting block as the fallback at buffer index 4.
     Shaders read that slot before a material binds its own lights (Constant shaders,
     early-exit paths), and an unbound buffer read is undefined.

     This lives here rather than in the bridge because the block must match
     VROSceneLightingUniforms exactly — the bridge used to keep a hand-written copy of
     that struct and it silently went stale the moment shadow fields were added.
     */
    void installDefaultLightingFallback(float ambient,
                                        float directionX, float directionY, float directionZ);

    // Bytes bound at the given buffer index on every encoder this driver opens,
    // as a fallback for shaders that read a slot before the material binds it
    // (Constant shaders, early-exit paths). Re-applied per encoder because Metal
    // buffer bindings do not survive the end of a render pass. Pass length 0 to
    // clear.
    void setFallbackUniformBytes(int bufferIndex, const void *bytes, size_t length);

    // ── VROMetalRenderPassHost ───────────────────────────────────────────────
    std::shared_ptr<VRODriver> getRenderPassDriver() override;
    id <MTLCommandBuffer> getFrameCommandBuffer() override { return _frameCommandBuffer; }
    void onRenderTargetEncoderBegan(id <MTLRenderCommandEncoder> encoder) override;
    void endActiveEncoder() override;

    /// True while a render command encoder is open on the frame's command buffer.
    ///
    /// CompositorServices aborts the process from cp_drawable_encode_present if the command
    /// buffer it is handed still has one, so the immersive render loop checks this before
    /// presenting rather than finding out as __BUG_IN_CLIENT__.
    bool hasOpenEncoder() const override { return _openEncoder != nil; }
    void resumeBoundTarget() override;
    void copyByDrawing(id <MTLTexture> source, MTLRenderPassDescriptor *pass, bool flipY) override;
    VROMetalFrameTimer *getFrameTimer() override { return _frameTimer.get(); }

    /*
     Turn frame timing on. Off by default: it costs a counter sample buffer and a completion
     handler per frame, which is not something to carry in a shipping build.
     */
    void setFrameTimingEnabled(bool enabled);
    VROMetalFrameTimer *getFrameTimerForBridge() { return _frameTimer.get(); }

    // ── VRODriver pure-virtual overrides ─────────────────────────────────────

    // Render target management
    bool bindRenderTarget(std::shared_ptr<VRORenderTarget> target,
                          VRORenderTargetUnbindOp unbindOp) override;
    void unbindRenderTarget() override;
    std::shared_ptr<VRORenderTarget> getRenderTarget() override {
        return _boundTarget ? _boundTarget : _displayTarget;
    }

    std::shared_ptr<VRORenderTarget> getDisplay() override { return _displayTarget; }

    std::shared_ptr<VRORenderTarget> newRenderTarget(VRORenderTargetType type,
                                                     int numAttachments,
                                                     int numImages,
                                                     bool enableMipmaps,
                                                     bool needsDepthStencil) override;

    // CompositorServices hands us a linear float drawable and composites in linear
    // space, so colour work happens in linear RGB with no software gamma pass. This is
    // also what gates HDR: VROChoreographer disables it outright while the driver
    // reports NonLinear.
    VROColorRenderingMode getColorRenderingMode() override {
        return VROColorRenderingMode::Linear;
    }

    // Bloom: the lighting shaders write the bloom buffer to a third colour attachment,
    // and VROGaussianBlurRenderPass has a Metal implementation.
    bool isBloomSupported()     override { return true; }

    /*
     A full-screen effect that shared code wrote in GLSL, translated to MSL and compiled.
     */
    std::shared_ptr<VROImagePostProcess> newImagePostProcess(std::shared_ptr<VROShaderProgram> program) override;

    /*
     A full-screen post-process running the named fragment function from Shaders.metal.
     Returns null if the function is missing.
     */
    std::shared_ptr<VROMetalPostProcess> newMetalPostProcess(const std::string &fragmentFunction);

    // Sound: VROSounds and one-shots play through VROSoundEngineApple, the players are
    // the iOS ones. The frame and pause hooks are overridden only for the sound engine.
    std::shared_ptr<VROSound> newSound(std::shared_ptr<VROSoundData> data, VROSoundType type) override;
    std::shared_ptr<VROSound> newSound(std::string resource, VROResourceType resourceType,
                                       VROSoundType type) override;
    bool playSoundOneShot(std::shared_ptr<VROSoundData> data, VROSoundType type,
                          VROVector3f position, float volume, VROSoundRolloffModel rolloffModel,
                          float minDistance, float maxDistance) override;
    std::shared_ptr<VROAudioPlayer> newAudioPlayer(std::shared_ptr<VROSoundData> data) override;
    std::shared_ptr<VROAudioPlayer> newAudioPlayer(std::string path, bool isLocal) override;
    std::shared_ptr<VROAudioPlayer> newStreamingAudioPlayer() override;
    void setSoundRoom(float sizeX, float sizeY, float sizeZ, std::string wallMaterial,
                      std::string ceilingMaterial, std::string floorMaterial) override;
    void willRenderFrame(const VRORenderContext &context) override;
    void pause() override;
    void resume() override;
    std::shared_ptr<VROSoundEngineApple> getSoundEngine() const { return _soundEngine; }

    /*
     Text. freetype is built from source for xros (ios/build_freetype_visionos.sh) and the
     library handle lives here, mirroring VRODriverOpenGLiOS. VROTypefaceiOS is reused as
     is: its CoreText font lookup works on visionOS, and only the glyph implementation and
     this handle differ from the iOS path.
     */
    std::shared_ptr<VROTypefaceCollection> newTypefaceCollection(std::string typefaceNames, int size,
                                                                  VROFontStyle style,
                                                                  VROFontWeight weight) override;

    FT_Library getFreetype() {
        return _freetype;
    }

private:
    const std::shared_ptr<VROSoundEngineApple> _soundEngine;
    std::shared_ptr<VRORenderTargetMetal> _displayTarget;
    std::shared_ptr<VRORenderTarget> _boundTarget;

    // The frame's command buffer, owned by the Swift render loop.
    id <MTLCommandBuffer> _frameCommandBuffer = nil;

    // The encoder currently open on _frameCommandBuffer, which must be ended
    // before any target can open another.
    id <MTLRenderCommandEncoder> _openEncoder = nil;

    std::unique_ptr<VROMetalFrameTimer> _frameTimer;

    // freetype, initialised on first use and torn down with the driver.
    FT_Library _freetype = nullptr;

    // Typefaces are cached by name+size+style+weight so repeated text nodes share a face.
    std::map<std::string, std::weak_ptr<VROTypeface>> _typefaces;

    // Fallback uniform bytes re-bound on every new encoder.
    std::vector<uint8_t> _fallbackUniformBytes;
    int _fallbackUniformIndex = -1;

    // The effects behind copyByDrawing, built on first use.
    std::shared_ptr<VROMetalPostProcess> _copyColor;
    std::shared_ptr<VROMetalPostProcess> _copyDepth;
};

#endif  // VRO_METAL
#endif  // VRODriverVisionOS_h
