//
//  VROMetalPostProcess.mm
//  ViroKit — visionOS
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

#include "VROMetalPostProcess.h"
#if VRO_METAL

#include "VRODriverMetal.h"
#include "VROTexture.h"
#include "VROTextureSubstrateMetal.h"
#include "VROLog.h"

static const size_t kVROPostProcessMaxTextures = 8;

VROMetalPostProcess::VROMetalPostProcess(id <MTLDevice> device,
                                         id <MTLFunction> vertexFunction,
                                         id <MTLFunction> fragmentFunction,
                                         std::shared_ptr<VROMetalShaderTranslator> translator)
    : _device(device)
    , _vertexFunction([vertexFunction retain])
    , _fragmentFunction([fragmentFunction retain])
    , _translator(translator)
    , _verticalFlip(false) {
}

VROMetalPostProcess::~VROMetalPostProcess() {
    for (auto &entry : _pipelineStates) {
        [entry.second release];
    }
    _pipelineStates.clear();
    [_vertexFunction release];
    [_fragmentFunction release];
}

void VROMetalPostProcess::setUniforms(const void *bytes, size_t length) {
    if (!bytes || length == 0) {
        _uniforms.clear();
        return;
    }
    _uniforms.assign((const uint8_t *)bytes, (const uint8_t *)bytes + length);
}

// ── Pipeline states ──────────────────────────────────────────────────────────

id <MTLRenderPipelineState> VROMetalPostProcess::pipelineState(const VROMetalTargetFormats &formats) {
    auto it = _pipelineStates.find(formats);
    if (it != _pipelineStates.end()) {
        return it->second;
    }

    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction   = _vertexFunction;
    descriptor.fragmentFunction = _fragmentFunction;
    for (int i = 0; i < formats.colorAttachmentCount; i++) {
        descriptor.colorAttachments[i].pixelFormat = formats.color;
        // The effect writes the first attachment only, and overwrites it. OpenGL adds bloom
        // back in with a blend mode; here that effect reads both inputs.
        descriptor.colorAttachments[i].writeMask = i == 0 ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
    }
    descriptor.depthAttachmentPixelFormat   = formats.depth;
    descriptor.stencilAttachmentPixelFormat = formats.stencil;
    descriptor.rasterSampleCount = formats.sampleCount;

    NSError *error = nil;
    id <MTLRenderPipelineState> state =
        [_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    [descriptor release];

    if (!state) {
        perr("VROMetalPostProcess: pipeline state failed for format %lu: %s",
              (unsigned long)formats.color,
              error ? [[error localizedDescription] UTF8String] : "unknown");
    }
    // Remembered when it failed too, so the error is not repeated every frame.
    _pipelineStates[formats] = state;
    return state;
}

// ── Draw ─────────────────────────────────────────────────────────────────────

void VROMetalPostProcess::draw(std::vector<std::shared_ptr<VROTexture>> &textures,
                               std::shared_ptr<VRODriver> &driver) {
    VRODriverMetal *metal = dynamic_cast<VRODriverMetal *>(driver.get());
    if (!isValid() || !metal) {
        return;
    }
    id <MTLRenderCommandEncoder> encoder = metal->getActiveEncoder();
    if (!encoder) {
        pwarn("VROMetalPostProcess: blit with no active encoder — is a render target bound?");
        return;
    }

    std::vector<id <MTLTexture>> inputs;
    for (const std::shared_ptr<VROTexture> &texture : textures) {
        VROTextureSubstrateMetal *substrate = texture
            ? dynamic_cast<VROTextureSubstrateMetal *>(texture->getSubstrate(0, driver, true)) : nullptr;
        inputs.push_back(substrate ? substrate->getTexture() : nil);
    }

    if (_translator) {
        _uniforms.resize(VROMetalShaderTranslator::kUniformSlots * 4 * sizeof(float));
        _translator->writeUniforms((float *)_uniforms.data(), nullptr, nullptr);
    }

    // A post-process covers the whole target and neither tests nor writes depth.
    [encoder setDepthStencilState:metal->getDepthStencilState(false, false)];
    encode(inputs, metal->getTargetFormats(), encoder);
}

void VROMetalPostProcess::encode(const std::vector<id <MTLTexture>> &textures,
                                 const VROMetalTargetFormats &formats,
                                 id <MTLRenderCommandEncoder> encoder) {
    id <MTLRenderPipelineState> state = pipelineState(formats);
    if (!state) {
        return;
    }
    [encoder setRenderPipelineState:state];
    [encoder setCullMode:MTLCullModeNone];

    const float flipY = _verticalFlip ? 1.0f : 0.0f;
    [encoder setVertexBytes:&flipY length:sizeof(flipY) atIndex:0];
    if (!_uniforms.empty()) {
        [encoder setFragmentBytes:_uniforms.data() length:_uniforms.size() atIndex:0];
    }
    for (size_t i = 0; i < textures.size() && i < kVROPostProcessMaxTextures; i++) {
        if (textures[i]) {
            [encoder setFragmentTexture:textures[i] atIndex:i];
        }
    }

    // Full-screen quad straight from vertex_id; no vertex buffer.
    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

// ── VROImagePostProcess ──────────────────────────────────────────────────────

void VROMetalPostProcess::blit(std::vector<std::shared_ptr<VROTexture>> textures,
                               std::shared_ptr<VRODriver> &driver) {
    draw(textures, driver);
}

void VROMetalPostProcess::begin(std::shared_ptr<VRODriver> &driver) {
    // Metal has no shader/VAO binding to hoist out of the loop: pipeline state and
    // bindings are set per encoder, and an encoder may change between blitOpt calls.
    // begin/end therefore have nothing to do, and blitOpt is the same as blit.
}

void VROMetalPostProcess::blitOpt(std::vector<std::shared_ptr<VROTexture>> textures,
                                  std::shared_ptr<VRODriver> &driver) {
    draw(textures, driver);
}

void VROMetalPostProcess::end(std::shared_ptr<VRODriver> &driver) {
}

#endif  // VRO_METAL
