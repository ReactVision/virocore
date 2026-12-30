//
//  VROMetalRasterState.h
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
//
//  Permission is hereby granted, free of charge, to any person obtaining
//  a copy of this software and associated documentation files (the
//  "Software"), to deal in the Software without restriction, including
//  without limitation the rights to use, copy, modify, merge, publish,
//  distribute, sublicense, and/or sell copies of the Software, and to
//  permit persons to whom the Software is furnished to do so, subject to
//  the following conditions:
//
//  The above copyright notice and this permission notice shall be included
//  in all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//  CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//  TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

#ifndef VROMetalRasterState_h
#define VROMetalRasterState_h

#include "VRODefines.h"
#if VRO_METAL

#include <Metal/Metal.h>
#include <cstdint>
#include <map>
#include "VRODriver.h"
#include "VROMaterial.h"

/*
 Stencil state for one side of a triangle, in the terms OpenGL sets it
 (glStencilFuncSeparate, glStencilOpSeparate, glStencilMaskSeparate). Fragments that
 fail the stencil or the depth test always keep the stored value.
 */
struct VROMetalStencilFace {
    MTLCompareFunction compare = MTLCompareFunctionAlways;
    MTLStencilOperation passOperation = MTLStencilOperationKeep;
    uint32_t readMask  = 0xFF;
    uint32_t writeMask = 0xFF;
    uint32_t reference = 0;
};

struct VROMetalStencilState {
    VROMetalStencilFace front;
    VROMetalStencilFace back;
};

/*
 The attachments of the pass being encoded. A pipeline state has to declare exactly
 these, so they are part of every pipeline cache key.
 */
struct VROMetalTargetFormats {
    int colorAttachmentCount = 0;
    MTLPixelFormat color   = MTLPixelFormatInvalid;
    MTLPixelFormat depth   = MTLPixelFormatInvalid;
    MTLPixelFormat stencil = MTLPixelFormatInvalid;
    int sampleCount = 1;

    bool operator<(const VROMetalTargetFormats &other) const;
};

/*
 The state OpenGL keeps in its context and Metal splits between encoder commands,
 depth-stencil states and pipeline states. VRODriverMetal records what the renderer
 asks for here; draws read it when they are encoded.
 */
struct VROMetalRasterState {
    VROCullMode cullMode = VROCullMode::Back;
    bool depthWriteEnabled  = true;
    bool depthReadEnabled   = true;
    bool stencilTestEnabled = false;
    VROBlendMode blendMode  = VROBlendMode::Alpha;
    VROColorMask renderTargetColorMask = VROColorMaskAll;
    VROColorMask materialColorMask     = VROColorMaskAll;

    /*
     The channels both the render target and the material allow, as glColorMask
     receives them on the OpenGL path.
     */
    MTLColorWriteMask colorWriteMask() const;
};

/*
 Configure a colour attachment for the given blend mode. The factors are those of
 VRODriverOpenGL::applyBlendFunction: targets hold premultiplied colour with coverage in
 alpha, and only Alpha, Screen and PremultiplyAlpha add coverage.
 */
void VROMetalApplyBlendMode(MTLRenderPipelineColorAttachmentDescriptor *attachment, VROBlendMode mode);

/*
 MTLDepthStencilState objects, created on first use. The references are not part of the
 key: Metal sets those on the encoder.
 */
class VROMetalDepthStencilCache {
public:
    VROMetalDepthStencilCache() {}
    ~VROMetalDepthStencilCache();
    VROMetalDepthStencilCache(const VROMetalDepthStencilCache &) = delete;
    VROMetalDepthStencilCache &operator=(const VROMetalDepthStencilCache &) = delete;

    /*
     The state for the given depth settings. Pass a null stencil for a target with no
     stencil attachment, or while the stencil test is off.
     */
    id <MTLDepthStencilState> get(id <MTLDevice> device, bool depthRead, bool depthWrite,
                                  const VROMetalStencilState *stencil);

    size_t size() const { return _states.size(); }

private:
    struct Key {
        uint32_t depth;
        uint64_t front;
        uint64_t back;
        bool operator<(const Key &other) const;
    };
    std::map<Key, id <MTLDepthStencilState>> _states;
};

#endif  // VRO_METAL
#endif  /* VROMetalRasterState_h */
