//
//  VROMetalPostProcess.h
//  ViroKit — visionOS
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
//  Full-screen post-process pass for Metal.
//
//  An effect is a fragment function. Those of the renderer's own passes are in
//  Shaders.metal; the image effects that shared code writes in GLSL are translated and
//  compiled by VRODriverVisionOS::newImagePostProcess.
//
//  The effect's parameters are one uniform block at fragment buffer index 0. Input
//  textures land on texture slots 0..N in the order given to blit(), matching the
//  OpenGL contract.
//
//  Pipeline states are cached per set of destination attachments, because the same effect
//  is blitted into RGBA16Float offscreen targets and into the drawable's own format
//  within a single frame.

#ifndef VROMetalPostProcess_h
#define VROMetalPostProcess_h

#include "VRODefines.h"
#if VRO_METAL

#include "VROImagePostProcess.h"
#include "VROMaterial.h" // VROBlendMode
#include "VROMetalRasterState.h"
#include "VROMetalShaderTranslator.h"
#include <Metal/Metal.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

class VROMetalPostProcess : public VROImagePostProcess {
public:

    /*
     The fragment function's signature is (VROPostProcessVertexOut [[stage_in]],
     constant <block> & [[buffer(0)]], texture2d<float> ... [[texture(0..N)]]).

     With a translator, the uniform block is filled from its modifiers before each blit;
     otherwise it is what setUniforms() gives. Both functions are retained.
     */
    VROMetalPostProcess(id <MTLDevice> device,
                        id <MTLFunction> vertexFunction,
                        id <MTLFunction> fragmentFunction,
                        std::shared_ptr<VROMetalShaderTranslator> translator = nullptr);
    virtual ~VROMetalPostProcess();

    /*
     Parameters for this effect, uploaded at fragment buffer index 0. Copied, so the
     caller keeps ownership. Safe to call between blits.
     */
    void setUniforms(const void *bytes, size_t length);

    bool isValid() const { return _vertexFunction != nil && _fragmentFunction != nil; }

    /*
     Draw the effect with the given encoder into attachments of the given formats. The
     encoder keeps its depth-stencil state, which blit() sets and this does not.
     */
    void encode(const std::vector<id <MTLTexture>> &textures, const VROMetalTargetFormats &formats,
                id <MTLRenderCommandEncoder> encoder);

    // ── VROImagePostProcess ──────────────────────────────────────────────────

    void setVerticalFlip(bool flip) override { _verticalFlip = flip; }
    /*
     Recorded only. Every Metal blit overwrites its whole target with blending
     off (see pipelineState), so the source, premultiplied or not,
     lands unchanged; that is what PremultiplyAlpha over a cleared target
     produces, the one mode the shared passes request.
     */
    void setBlendMode(VROBlendMode mode) override { _blendMode = mode; }

    void blit(std::vector<std::shared_ptr<VROTexture>> textures,
              std::shared_ptr<VRODriver> &driver) override;
    void begin(std::shared_ptr<VRODriver> &driver) override;
    void blitOpt(std::vector<std::shared_ptr<VROTexture>> textures,
                 std::shared_ptr<VRODriver> &driver) override;
    void end(std::shared_ptr<VRODriver> &driver) override;

private:

    id <MTLRenderPipelineState> pipelineState(const VROMetalTargetFormats &formats);
    void draw(std::vector<std::shared_ptr<VROTexture>> &textures,
              std::shared_ptr<VRODriver> &driver);

    id <MTLDevice>   _device;
    id <MTLFunction> _vertexFunction;
    id <MTLFunction> _fragmentFunction;
    std::map<VROMetalTargetFormats, id <MTLRenderPipelineState>> _pipelineStates;

    std::shared_ptr<VROMetalShaderTranslator> _translator;
    std::vector<uint8_t> _uniforms;
    bool _verticalFlip;
    VROBlendMode _blendMode = VROBlendMode::Alpha;
};

#endif  // VRO_METAL
#endif  // VROMetalPostProcess_h
