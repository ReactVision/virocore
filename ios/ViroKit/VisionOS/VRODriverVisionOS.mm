// VRODriverVisionOS.mm
// ViroKit — visionOS

#include "VRODriverVisionOS.h"
#if VRO_METAL

#include "VRORenderTargetMetal.h"
#include "VROMetalPostProcess.h"
#include "VROMetalShaderTranslator.h"
#include "VROShaderModifier.h"
#include "VROShaderProgram.h"
#include "VROTypefaceiOS.h"
#include "VROTypefaceCollection.h"
#include "VROStringUtil.h"
#include "VROLog.h"
#include "VROLight.h"
#include "VROSharedStructures.h"
#include "VROAudioPlayeriOS.h"
#include "VROAudioPlayerStreamiOS.h"
#include "VROSoundApple.h"
#include "VROSoundEngineApple.h"

// ── Constructor ──────────────────────────────────────────────────────────────

VRODriverVisionOS::VRODriverVisionOS(id <MTLDevice> device)
    : VRODriverMetal(device), _soundEngine(VROSoundEngineApple::create())
{
    // CompositorServices pixel formats (matching ViroImmersiveSpace.swift LayerConfiguration)
    setColorPixelFormat(MTLPixelFormatBGRA8Unorm_sRGB);
    setDepthPixelFormat(MTLPixelFormatDepth32Float);
    setSampleCount(1);

    _displayTarget = std::make_shared<VRORenderTargetMetal>();
    _displayTarget->setRenderPassHost(this);
}

// ── Active encoder ────────────────────────────────────────────────────────────

void VRODriverVisionOS::setFrameTimingEnabled(bool enabled) {
    if (enabled && !_frameTimer) {
        _frameTimer = std::unique_ptr<VROMetalFrameTimer>(new VROMetalFrameTimer(getDevice()));
        pinfo("VRODriverVisionOS: frame timing enabled (per-pass GPU timing %s)",
              _frameTimer->supportsPassTiming() ? "available" : "unavailable");
    } else if (!enabled) {
        _frameTimer.reset();
    }
}

void VRODriverVisionOS::setFrameCommandBuffer(id <MTLCommandBuffer> commandBuffer) {
    _frameCommandBuffer = commandBuffer;
}

void VRODriverVisionOS::beginDisplayPass(MTLRenderPassDescriptor *descriptor) {
    _displayTarget->setDisplayPass(descriptor);
    // Nothing is bound until the base render pass binds its output target, so a
    // stale binding from the previous eye must not suppress that bind().
    _boundTarget = nullptr;
}

void VRODriverVisionOS::endDisplayPass() {
    _displayTarget->endDisplayPass();
    _boundTarget = nullptr;
}

// ── VROMetalRenderPassHost ────────────────────────────────────────────────────

std::shared_ptr<VRODriver> VRODriverVisionOS::getRenderPassDriver() {
    return std::static_pointer_cast<VRODriver>(shared_from_this());
}

void VRODriverVisionOS::installDefaultLightingFallback(float ambient,
                                                       float directionX,
                                                       float directionY,
                                                       float directionZ) {
    VROSceneLightingUniforms uniforms = {};
    uniforms.ambient_light_color = (vector_float3){ ambient, ambient, ambient };
    uniforms.num_lights = 1;
    uniforms.lights[0].type = (int) VROLightType::Directional;
    uniforms.lights[0].color = (vector_float3){ 1.0f, 1.0f, 1.0f };
    uniforms.lights[0].direction = (vector_float3){ directionX, directionY, directionZ };
    uniforms.lights[0].attenuation_falloff_exp = 1.0f;

    // -1 means "casts no shadow". Zero would point at slice 0 of the shadow map and
    // make every fragment sample a map that was never rendered.
    for (int i = 0; i < 8; i++) {
        uniforms.lights[i].shadow_map_index = -1;
    }

    setFallbackUniformBytes(4, &uniforms, sizeof(uniforms));
}

void VRODriverVisionOS::setFallbackUniformBytes(int bufferIndex, const void *bytes, size_t length) {
    if (!bytes || length == 0) {
        _fallbackUniformIndex = -1;
        _fallbackUniformBytes.clear();
        return;
    }
    _fallbackUniformIndex = bufferIndex;
    _fallbackUniformBytes.assign((const uint8_t *)bytes, (const uint8_t *)bytes + length);
}

void VRODriverVisionOS::onRenderTargetEncoderBegan(id <MTLRenderCommandEncoder> encoder) {
    _openEncoder = encoder;
    VRODriverMetal::setActiveEncoder(encoder);

    if (encoder && _fallbackUniformIndex >= 0 && !_fallbackUniformBytes.empty()) {
        [encoder setVertexBytes:_fallbackUniformBytes.data()
                         length:_fallbackUniformBytes.size()
                        atIndex:_fallbackUniformIndex];
        [encoder setFragmentBytes:_fallbackUniformBytes.data()
                           length:_fallbackUniformBytes.size()
                          atIndex:_fallbackUniformIndex];
    }
}

void VRODriverVisionOS::endActiveEncoder() {
    if (!_openEncoder) {
        return;
    }
    [_openEncoder endEncoding];
    _openEncoder = nil;
    VRODriverMetal::setActiveEncoder(nil);
}

// ── Render target management ──────────────────────────────────────────────────

bool VRODriverVisionOS::bindRenderTarget(std::shared_ptr<VRORenderTarget> target,
                                          VRORenderTargetUnbindOp unbindOp) {
    if (!target) {
        return false;
    }
    if (unbindOp == VRORenderTargetUnbindOp::Invalidate && _boundTarget) {
        _boundTarget->invalidate();
    }
    // Already bound and writing to the same face / slice / mip: nothing to do. A changed
    // selection still needs a fresh encoder, which is how the six faces of a cubemap get
    // rendered one after another into the same target.
    VRORenderTargetMetal *metalTarget = dynamic_cast<VRORenderTargetMetal *>(target.get());
    if (_boundTarget == target && !(metalTarget && metalTarget->needsRebind())) {
        if (!_openEncoder) {
            resumeBoundTarget();
        }
        return false;
    }
    std::shared_ptr<VRORenderTarget> previous = _boundTarget;
    target->bind();
    _boundTarget = target;
    if (unbindOp == VRORenderTargetUnbindOp::CopyStencilAndInvalidate && previous && previous != target) {
        previous->blitStencil(target, false, getRenderPassDriver());
    }
    return true;
}

void VRODriverVisionOS::resumeBoundTarget() {
    if (VRORenderTargetMetal *target = dynamic_cast<VRORenderTargetMetal *>(_boundTarget.get())) {
        target->resume();
    }
}

void VRODriverVisionOS::copyByDrawing(id <MTLTexture> source, MTLRenderPassDescriptor *pass, bool flipY) {
    const bool copiesColor = pass.colorAttachments[0].texture != nil;
    std::shared_ptr<VROMetalPostProcess> &effect = copiesColor ? _copyColor : _copyDepth;
    if (!effect) {
        effect = newMetalPostProcess(copiesColor ? "post_blit" : "post_copy_depth");
    }
    if (!_frameCommandBuffer || !effect) {
        pwarn("Cannot copy a render target: %s", _frameCommandBuffer ? "the copy shader is missing"
                                                                     : "no frame is being drawn");
        return;
    }

    VROMetalTargetFormats formats;
    if (copiesColor) {
        formats.colorAttachmentCount = 1;
        formats.color = pass.colorAttachments[0].texture.pixelFormat;
        formats.sampleCount = (int)pass.colorAttachments[0].texture.sampleCount;
    } else {
        formats.depth = pass.depthAttachment.texture.pixelFormat;
        if (pass.stencilAttachment.texture) {
            formats.stencil = pass.stencilAttachment.texture.pixelFormat;
        }
    }

    const bool interrupted = _openEncoder != nil;
    endActiveEncoder();
    id <MTLRenderCommandEncoder> encoder = [_frameCommandBuffer renderCommandEncoderWithDescriptor:pass];
    [encoder setDepthStencilState:getDepthStencilState(false, !copiesColor)];
    effect->setVerticalFlip(flipY);
    effect->encode({ source }, formats, encoder);
    [encoder endEncoding];
    if (interrupted) {
        resumeBoundTarget();
    }
}

void VRODriverVisionOS::unbindRenderTarget() {
    endActiveEncoder();
    _boundTarget = nullptr;
}

std::shared_ptr<VRORenderTarget> VRODriverVisionOS::newRenderTarget(
    VRORenderTargetType type,
    int numAttachments,
    int numImages,
    bool enableMipmaps,
    bool needsDepthStencil)
{
    return std::make_shared<VRORenderTargetMetal>(type, numAttachments, numImages,
                                                  enableMipmaps, needsDepthStencil,
                                                  getDevice(), this);
}

// ── Post-process ──────────────────────────────────────────────────────────────

// The fragment function that runs the Image modifiers of a program. GLSL puts the origin of
// textures and of gl_FragCoord at the bottom left, Metal at the top left; the effects are
// written for the former, so coordinates are flipped going in and again when sampling.
static std::string imageEffectSource(const VROShaderProgram &program, const VROMetalShaderTranslator &translator) {
    std::string parameters, locals, body;
    int index = 0;
    for (const std::string &name : program.getSamplers()) {
        parameters += ",\n    texture2d<float> " + name + "_input [[ texture(" + std::to_string(index++) + ") ]]";
        locals += "    const VROImageInput " + name + " = { " + name + "_input };\n" +
                  "    constexpr sampler " + name + "_sampler(coord::normalized, filter::linear, address::clamp_to_edge);\n";
    }
    if (!program.getSamplers().empty()) {
        locals += "    const float4 gl_FragCoord = float4(in.position.x, " +
                  std::string("float(") + program.getSamplers().front() + "_input.get_height()) - in.position.y, "
                  "in.position.zw);\n";
    }
    for (const std::shared_ptr<VROShaderModifier> &modifier : program.getModifiers()) {
        std::string code = translator.translate(modifier, "_custom");
        VROStringUtil::replaceAll(code, "return;", "return frag_color;");
        body += code;
    }
    return std::string("#include <metal_stdlib>\nusing namespace metal;\n") +
        VROMetalShaderTranslator::supportSource() + R"MSL(
struct VROImageInput {
    texture2d<float> image;
};
static float4 VROTexture(VROImageInput source, sampler source_sampler, float2 uv) {
    return source.image.sample(source_sampler, float2(uv.x, 1.0 - uv.y));
}
static int2 VROTextureSize(VROImageInput source, int lod) {
    return VROTextureSize(source.image, lod);
}
struct VROCustomUniforms {
    float4 slots[)MSL" + std::to_string(VROMetalShaderTranslator::kUniformSlots) + R"MSL(];
};
struct VROPostProcessVertexOut {
    float4 position [[ position ]];
    float2 texcoord;
};
fragment float4 image_effect(VROPostProcessVertexOut in [[ stage_in ]],
    constant VROCustomUniforms &_custom [[ buffer(0) ]])MSL" + parameters + ") {\n" +
        "    const float2 v_texcoord = float2(in.texcoord.x, 1.0 - in.texcoord.y);\n" +
        "    float4 frag_color = float4(0.0);\n" + locals + body + "\n    return frag_color;\n}\n";
}

std::shared_ptr<VROImagePostProcess> VRODriverVisionOS::newImagePostProcess(
    std::shared_ptr<VROShaderProgram> program)
{
    std::shared_ptr<VROMetalShaderTranslator> translator =
        std::make_shared<VROMetalShaderTranslator>(program->getModifiers());
    id <MTLLibrary> library = newLibraryWithSource(imageEffectSource(*program, *translator));
    id <MTLFunction> fragmentFunction = [library newFunctionWithName:@"image_effect"];
    // Without the function (the compile error is logged) the effect draws nothing.
    std::shared_ptr<VROImagePostProcess> effect = std::make_shared<VROMetalPostProcess>(
        getDevice(), VROMaterialSubstrateMetal::getPooledFunction("post_process_vertex", getLibrary()),
        fragmentFunction, translator);
    [fragmentFunction release];
    [library release];
    return effect;
}

std::shared_ptr<VROMetalPostProcess> VRODriverVisionOS::newMetalPostProcess(
    const std::string &fragmentFunction)
{
    std::shared_ptr<VROMetalPostProcess> postProcess = std::make_shared<VROMetalPostProcess>(
        getDevice(), VROMaterialSubstrateMetal::getPooledFunction("post_process_vertex", getLibrary()),
        VROMaterialSubstrateMetal::getPooledFunction(fragmentFunction, getLibrary()));
    return postProcess->isValid() ? postProcess : nullptr;
}

// ── Typeface ──────────────────────────────────────────────────────────────────

std::shared_ptr<VROTypefaceCollection> VRODriverVisionOS::newTypefaceCollection(
    std::string typefaceNames, int size, VROFontStyle style, VROFontWeight weight)
{
    if (_freetype == nullptr) {
        if (FT_Init_FreeType(&_freetype)) {
            pinfo("VRODriverVisionOS: could not initialise freetype — text will not render");
            return nullptr;
        }
    }

    std::shared_ptr<VRODriver> driver = std::static_pointer_cast<VRODriver>(shared_from_this());

    std::vector<std::shared_ptr<VROTypeface>> typefaces;
    for (const std::string &name : VROStringUtil::split(typefaceNames, ",", true)) {
        std::shared_ptr<VROTypeface> typeface =
            std::make_shared<VROTypefaceiOS>(VROStringUtil::trim(name), size, style, weight, driver);
        typeface->loadFace();
        typefaces.push_back(typeface);
    }
    return std::make_shared<VROTypefaceCollection>(typefaces);
}

// ── Sound ─────────────────────────────────────────────────────────────────────

std::shared_ptr<VROSound> VRODriverVisionOS::newSound(std::shared_ptr<VROSoundData> data, VROSoundType type) {
    return VROSoundApple::create(data, _soundEngine, type);
}

std::shared_ptr<VROSound> VRODriverVisionOS::newSound(std::string resource, VROResourceType resourceType,
                                                      VROSoundType type) {
    return VROSoundApple::create(resource, resourceType, _soundEngine, type);
}

bool VRODriverVisionOS::playSoundOneShot(std::shared_ptr<VROSoundData> data, VROSoundType type,
                                         VROVector3f position, float volume, VROSoundRolloffModel rolloffModel,
                                         float minDistance, float maxDistance) {
    return _soundEngine->playOneShot(data, type, position, volume, rolloffModel, minDistance, maxDistance);
}

std::shared_ptr<VROAudioPlayer> VRODriverVisionOS::newAudioPlayer(std::shared_ptr<VROSoundData> data) {
    return std::make_shared<VROAudioPlayeriOS>(data);
}

std::shared_ptr<VROAudioPlayer> VRODriverVisionOS::newAudioPlayer(std::string path, bool isLocal) {
    return std::make_shared<VROAudioPlayeriOS>(path, isLocal);
}

std::shared_ptr<VROAudioPlayer> VRODriverVisionOS::newStreamingAudioPlayer() {
    return std::make_shared<VROAudioPlayerStreamiOS>();
}

void VRODriverVisionOS::setSoundRoom(float sizeX, float sizeY, float sizeZ, std::string wallMaterial,
                                     std::string ceilingMaterial, std::string floorMaterial) {
    _soundEngine->setRoom(sizeX, sizeY, sizeZ, wallMaterial, ceilingMaterial, floorMaterial);
}

void VRODriverVisionOS::willRenderFrame(const VRORenderContext &context) {
    VRODriverMetal::willRenderFrame(context);
    _soundEngine->updateListener(context);
}

void VRODriverVisionOS::pause() {
    VRODriverMetal::pause();
    _soundEngine->pause();
}

void VRODriverVisionOS::resume() {
    VRODriverMetal::resume();
    _soundEngine->resume();
}

#endif  // VRO_METAL
