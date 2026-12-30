//
//  VROMetalRasterState.cpp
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

#include "VROMetalRasterState.h"
#if VRO_METAL

#include <tuple>

bool VROMetalTargetFormats::operator<(const VROMetalTargetFormats &other) const {
    return std::tie(colorAttachmentCount, color, depth, stencil, sampleCount) <
           std::tie(other.colorAttachmentCount, other.color, other.depth, other.stencil, other.sampleCount);
}

MTLColorWriteMask VROMetalRasterState::colorWriteMask() const {
    const int mask = renderTargetColorMask & materialColorMask;
    MTLColorWriteMask result = MTLColorWriteMaskNone;
    if (mask & VROColorMaskRed)   { result |= MTLColorWriteMaskRed; }
    if (mask & VROColorMaskGreen) { result |= MTLColorWriteMaskGreen; }
    if (mask & VROColorMaskBlue)  { result |= MTLColorWriteMaskBlue; }
    if (mask & VROColorMaskAlpha) { result |= MTLColorWriteMaskAlpha; }
    return result;
}

static void setBlend(MTLRenderPipelineColorAttachmentDescriptor *attachment,
                     MTLBlendOperation rgbOperation,
                     MTLBlendFactor sourceRGB, MTLBlendFactor destinationRGB,
                     MTLBlendFactor sourceAlpha, MTLBlendFactor destinationAlpha) {
    attachment.blendingEnabled             = YES;
    attachment.rgbBlendOperation           = rgbOperation;
    attachment.alphaBlendOperation         = MTLBlendOperationAdd;
    attachment.sourceRGBBlendFactor        = sourceRGB;
    attachment.destinationRGBBlendFactor   = destinationRGB;
    attachment.sourceAlphaBlendFactor      = sourceAlpha;
    attachment.destinationAlphaBlendFactor = destinationAlpha;
}

void VROMetalApplyBlendMode(MTLRenderPipelineColorAttachmentDescriptor *attachment, VROBlendMode mode) {
    switch (mode) {
        case VROBlendMode::None:
            attachment.blendingEnabled = NO;
            break;
        case VROBlendMode::Alpha:
            setBlend(attachment, MTLBlendOperationAdd,
                     MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
                     MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha);
            break;
        case VROBlendMode::Add:
            setBlend(attachment, MTLBlendOperationAdd,
                     MTLBlendFactorSourceAlpha, MTLBlendFactorOne,
                     MTLBlendFactorZero, MTLBlendFactorOne);
            break;
        case VROBlendMode::Multiply:
            setBlend(attachment, MTLBlendOperationAdd,
                     MTLBlendFactorDestinationColor, MTLBlendFactorZero,
                     MTLBlendFactorZero, MTLBlendFactorOne);
            break;
        case VROBlendMode::Subtract:
            setBlend(attachment, MTLBlendOperationReverseSubtract,
                     MTLBlendFactorSourceAlpha, MTLBlendFactorOne,
                     MTLBlendFactorZero, MTLBlendFactorOne);
            break;
        case VROBlendMode::Screen:
            setBlend(attachment, MTLBlendOperationAdd,
                     MTLBlendFactorOne, MTLBlendFactorOneMinusSourceColor,
                     MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha);
            break;
        case VROBlendMode::PremultiplyAlpha:
            setBlend(attachment, MTLBlendOperationAdd,
                     MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha,
                     MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha);
            break;
    }
}

bool VROMetalDepthStencilCache::Key::operator<(const Key &other) const {
    return std::tie(depth, front, back) < std::tie(other.depth, other.front, other.back);
}

// Compare function and operation fit in a byte each; the masks are 8 bit, as is every
// stencil format Metal has. Bit 32 tells "no stencil" from a face of all zeros.
static uint64_t stencilFaceKey(const VROMetalStencilFace &face) {
    return (uint64_t)(face.compare & 0xFF)
         | ((uint64_t)(face.passOperation & 0xFF) << 8)
         | ((uint64_t)(face.readMask & 0xFF) << 16)
         | ((uint64_t)(face.writeMask & 0xFF) << 24)
         | (1ull << 32);
}

static MTLStencilDescriptor *newStencilDescriptor(const VROMetalStencilFace &face) {
    MTLStencilDescriptor *descriptor = [[MTLStencilDescriptor alloc] init];
    descriptor.stencilCompareFunction    = face.compare;
    descriptor.stencilFailureOperation   = MTLStencilOperationKeep;
    descriptor.depthFailureOperation     = MTLStencilOperationKeep;
    descriptor.depthStencilPassOperation = face.passOperation;
    descriptor.readMask  = face.readMask;
    descriptor.writeMask = face.writeMask;
    return descriptor;
}

VROMetalDepthStencilCache::~VROMetalDepthStencilCache() {
    for (auto &entry : _states) {
        [entry.second release];
    }
}

id <MTLDepthStencilState> VROMetalDepthStencilCache::get(id <MTLDevice> device, bool depthRead, bool depthWrite,
                                                         const VROMetalStencilState *stencil) {
    Key key;
    key.depth = (depthRead ? 1 : 0) | (depthWrite ? 2 : 0);
    key.front = stencil ? stencilFaceKey(stencil->front) : 0;
    key.back  = stencil ? stencilFaceKey(stencil->back)  : 0;

    auto it = _states.find(key);
    if (it != _states.end()) {
        return it->second;
    }

    MTLDepthStencilDescriptor *descriptor = [[MTLDepthStencilDescriptor alloc] init];
    // LessEqual, as the OpenGL path: an outgoing and an incoming material draw the same
    // face at the same depth, and the second must not fail.
    descriptor.depthCompareFunction = depthRead ? MTLCompareFunctionLessEqual : MTLCompareFunctionAlways;
    descriptor.depthWriteEnabled    = depthWrite;
    if (stencil) {
        MTLStencilDescriptor *front = newStencilDescriptor(stencil->front);
        MTLStencilDescriptor *back  = newStencilDescriptor(stencil->back);
        descriptor.frontFaceStencil = front;
        descriptor.backFaceStencil  = back;
        [front release];
        [back release];
    }

    id <MTLDepthStencilState> state = [device newDepthStencilStateWithDescriptor:descriptor];
    [descriptor release];
    _states[key] = state;
    return state;
}

#endif  // VRO_METAL
