//
//  VRODriverMetal.cpp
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

#include "VRODriverMetal.h"
#if VRO_METAL

#include "VRORenderTargetMetal.h"
#include "VROVertexBufferMetal.h"
#include "VROData.h"
#include "VROLog.h"

VROMetalTargetFormats VRODriverMetal::getTargetFormats() {
    std::shared_ptr<VRORenderTarget> bound = getRenderTarget();
    VRORenderTargetMetal *target = dynamic_cast<VRORenderTargetMetal *>(bound.get());
    VROMetalTargetFormats formats;
    if (target && target->getFormats(&formats)) {
        return formats;
    }
    formats.colorAttachmentCount = 1;
    formats.color       = _colorPixelFormat;
    formats.depth       = _depthPixelFormat;
    formats.stencil     = _stencilPixelFormat;
    formats.sampleCount = _sampleCount;
    return formats;
}

static MTLCullMode toMetalCullMode(VROCullMode mode) {
    switch (mode) {
        case VROCullMode::Back:  return MTLCullModeBack;
        case VROCullMode::Front: return MTLCullModeFront;
        case VROCullMode::None:  return MTLCullModeNone;
    }
    return MTLCullModeNone;
}

void VRODriverMetal::applyRasterState(id <MTLRenderCommandEncoder> encoder, const VROMetalTargetFormats &formats) {
    // OpenGL's default winding, which every Viro geometry is built for.
    [encoder setFrontFacingWinding:MTLWindingCounterClockwise];
    [encoder setCullMode:toMetalCullMode(_rasterState.cullMode)];

    // Without a depth attachment there is nothing to test against, as in OpenGL.
    const bool hasDepth = formats.depth != MTLPixelFormatInvalid;
    const bool depthRead  = hasDepth && _rasterState.depthReadEnabled;
    const bool depthWrite = hasDepth && _rasterState.depthWriteEnabled;

    const VROMetalStencilState *stencil = nullptr;
    std::shared_ptr<VRORenderTarget> bound = getRenderTarget();
    if (_rasterState.stencilTestEnabled && formats.stencil != MTLPixelFormatInvalid) {
        VRORenderTargetMetal *target = dynamic_cast<VRORenderTargetMetal *>(bound.get());
        if (target) {
            stencil = &target->getStencilState();
        }
    }

    [encoder setDepthStencilState:_depthStencilStates.get(_device, depthRead, depthWrite, stencil)];
    if (stencil) {
        [encoder setStencilFrontReferenceValue:stencil->front.reference
                            backReferenceValue:stencil->back.reference];
    }
}

VROTextureSubstrate *VRODriverMetal::newTextureSubstrate(VROTextureType type,
                                                         VROTextureFormat format,
                                                         VROTextureInternalFormat internalFormat, bool sRGB,
                                                         VROMipmapMode mipmapMode,
                                                         std::vector<std::shared_ptr<VROData>> &data,
                                                         int width, int height, std::vector<uint32_t> mipSizes,
                                                         VROWrapMode wrapS, VROWrapMode wrapT,
                                                         VROFilterMode minFilter, VROFilterMode magFilter,
                                                         VROFilterMode mipFilter) {
    // The substrate always exists, so VROTexture counts as hydrated and does not retry
    // every frame. Where the data cannot be uploaded it has no MTLTexture: the reason is
    // logged once and draws bind the blank texture in its place.
    VROTextureSubstrateMetal *substrate =
        new VROTextureSubstrateMetal(type, format, sRGB, mipmapMode, data, width, height, mipSizes, *this);
    substrate->setSamplerModes(wrapS, wrapT, minFilter, magFilter, mipFilter);
    return substrate;
}

std::shared_ptr<VROVertexBuffer> VRODriverMetal::newVertexBuffer(std::shared_ptr<VROData> data) {
    return newVertexBuffer(data, VROVertexBufferUsage::Static);
}

std::shared_ptr<VROVertexBuffer> VRODriverMetal::newVertexBuffer(std::shared_ptr<VROData> data,
                                                                 VROVertexBufferUsage usage) {
    return std::make_shared<VROVertexBufferMetal>(data, usage);
}

#endif  // VRO_METAL
