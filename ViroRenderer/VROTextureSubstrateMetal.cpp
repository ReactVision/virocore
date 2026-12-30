//
//  VROTextureSubstrateMetal.cpp
//  ViroRenderer
//
//  Created by Raj Advani on 12/4/15.
//  Copyright © 2015 Viro Media. All rights reserved.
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

#include "VROTextureSubstrateMetal.h"
#if VRO_METAL

#include "VROTexture.h"
#include "VROData.h"
#include "VRODriverMetal.h"
#include "VROLog.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

/*
 How the texels of a VROTextureFormat are laid out for Metal. Sizes are per block; an
 uncompressed format is a 1x1 block.
 */
struct VROMetalTexelLayout {
    MTLPixelFormat pixelFormat = MTLPixelFormatInvalid;
    int blockDimension = 1;
    int bytesPerBlock  = 4;

    size_t bytesPerRow(int width) const {
        return (size_t)((width + blockDimension - 1) / blockDimension) * bytesPerBlock;
    }
    size_t bytesPerImage(int width, int height) const {
        return bytesPerRow(width) * ((height + blockDimension - 1) / blockDimension);
    }
};

/*
 The texels of one face, either the caller's own bytes or a converted copy.
 */
struct VROMetalTexels {
    const uint8_t *bytes = nullptr;
    size_t length = 0;
    std::vector<uint8_t> converted;

    void useConverted() {
        bytes  = converted.data();
        length = converted.size();
    }
};

uint16_t floatToHalf(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const uint16_t sign = (uint16_t)((bits >> 16) & 0x8000);
    const uint32_t magnitude = bits & 0x7FFFFFFF;
    if (magnitude > 0x7F800000) {                       // NaN
        return sign | 0x7E00;
    }
    if (magnitude >= 0x477FF000) {                      // rounds past the largest half
        return magnitude == 0x7F800000 ? (sign | 0x7C00) : (sign | 0x7BFF);
    }
    if (magnitude < 0x38800000) {                       // subnormal or zero
        return sign | (uint16_t)lrintf(fabsf(value) * 16777216.0f);
    }
    const uint32_t rebased = magnitude - 0x38000000;    // exponent bias 127 to 15
    const uint32_t rounding = 0x0FFF + ((rebased >> 13) & 1);
    return sign | (uint16_t)((rebased + rounding) >> 13);
}

/*
 Apple GPUs, which are every visionOS device and every Apple silicon Mac, sample ETC2 and
 ASTC. An Intel Mac's GPU does not.
 */
bool supportsMobileCompression(id <MTLDevice> device) {
    return [device supportsFamily:MTLGPUFamilyApple2];
}

bool layoutForFormat(VROTextureFormat format, bool sRGB, id <MTLDevice> device, VROMetalTexelLayout *layout) {
    switch (format) {
        case VROTextureFormat::RGBA8:
        case VROTextureFormat::RGB8:
            // RGB8 images also hold four bytes per texel (see VROImage).
            layout->pixelFormat = sRGB ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
            layout->bytesPerBlock = 4;
            return true;
        case VROTextureFormat::RGB565:
            // Expanded to RGBA8: B5G6R5Unorm exists on Apple GPUs only.
            layout->pixelFormat = MTLPixelFormatRGBA8Unorm;
            layout->bytesPerBlock = 4;
            return true;
        case VROTextureFormat::RGB9_E5:
            layout->pixelFormat = MTLPixelFormatRGB9E5Float;
            layout->bytesPerBlock = 4;
            return true;
        case VROTextureFormat::RGB16F:
            // Metal has no three-channel half format.
            layout->pixelFormat = MTLPixelFormatRGBA16Float;
            layout->bytesPerBlock = 8;
            return true;
        case VROTextureFormat::R32F:
            layout->pixelFormat = MTLPixelFormatR32Float;
            layout->bytesPerBlock = 4;
            return true;
        case VROTextureFormat::R8:
            layout->pixelFormat = MTLPixelFormatR8Unorm;
            layout->bytesPerBlock = 1;
            return true;
        case VROTextureFormat::ETC2_RGBA8_EAC:
            if (!supportsMobileCompression(device)) {
                return false;
            }
            layout->pixelFormat = sRGB ? MTLPixelFormatEAC_RGBA8_sRGB : MTLPixelFormatEAC_RGBA8;
            layout->blockDimension = 4;
            layout->bytesPerBlock = 16;
            return true;
        case VROTextureFormat::ASTC_4x4_LDR:
            if (!supportsMobileCompression(device)) {
                return false;
            }
            layout->pixelFormat = sRGB ? MTLPixelFormatASTC_4x4_sRGB : MTLPixelFormatASTC_4x4_LDR;
            layout->blockDimension = 4;
            layout->bytesPerBlock = 16;
            return true;
    }
    return false;
}

/*
 Read one face's data, converting the two formats Metal cannot take as they are. Returns
 false when the data is missing or too short for level 0.
 */
bool readTexels(VROTextureFormat format, const std::shared_ptr<VROData> &data, int width, int height,
                const VROMetalTexelLayout &layout, VROMetalTexels *texels) {
    if (!data || !data->getData()) {
        return false;
    }
    const uint8_t *source = (const uint8_t *)data->getData();
    const size_t available = (size_t)data->getDataLength();
    const size_t count = (size_t)width * height;

    if (format == VROTextureFormat::RGB565) {
        if (available < count * sizeof(uint16_t)) {
            return false;
        }
        texels->converted.resize(count * 4);
        for (size_t i = 0; i < count; i++) {
            uint16_t texel;
            memcpy(&texel, source + i * sizeof(texel), sizeof(texel));
            const int r = (texel >> 11) & 0x1F, g = (texel >> 5) & 0x3F, b = texel & 0x1F;
            texels->converted[i * 4 + 0] = (uint8_t)((r << 3) | (r >> 2));
            texels->converted[i * 4 + 1] = (uint8_t)((g << 2) | (g >> 4));
            texels->converted[i * 4 + 2] = (uint8_t)((b << 3) | (b >> 2));
            texels->converted[i * 4 + 3] = 255;
        }
        texels->useConverted();
        return true;
    }
    if (format == VROTextureFormat::RGB16F) {
        // The source is three 32-bit floats per texel, as the OpenGL path uploads it.
        if (available < count * 3 * sizeof(float)) {
            return false;
        }
        texels->converted.resize(count * 4 * sizeof(uint16_t));
        uint16_t *halves = (uint16_t *)texels->converted.data();
        const uint16_t one = floatToHalf(1.0f);
        for (size_t i = 0; i < count; i++) {
            float rgb[3];
            memcpy(rgb, source + i * sizeof(rgb), sizeof(rgb));
            halves[i * 4 + 0] = floatToHalf(rgb[0]);
            halves[i * 4 + 1] = floatToHalf(rgb[1]);
            halves[i * 4 + 2] = floatToHalf(rgb[2]);
            halves[i * 4 + 3] = one;
        }
        texels->useConverted();
        return true;
    }
    texels->bytes  = source;
    texels->length = available;
    return available >= layout.bytesPerImage(width, height);
}

}  // namespace

VROTextureSubstrateMetal::VROTextureSubstrateMetal(id <MTLTexture> texture, CFTypeRef backing) :
    _texture([texture retain]),
    _backing(backing ? CFRetain(backing) : nullptr),
    _ownsTexture(true) {
    ALLOCATION_TRACKER_ADD(TextureSubstrates, 1);
}

VROTextureSubstrateMetal::VROTextureSubstrateMetal(VROTextureType type, VROTextureFormat format,
                                                   bool sRGB, VROMipmapMode mipmapMode,
                                                   const std::vector<std::shared_ptr<VROData>> &faces,
                                                   int width, int height,
                                                   const std::vector<uint32_t> &mipSizes,
                                                   VRODriverMetal &driver) :
    _texture(nil),
    _ownsTexture(true) {
    ALLOCATION_TRACKER_ADD(TextureSubstrates, 1);

    const bool isCube = type == VROTextureType::TextureCube;
    if ((type != VROTextureType::Texture2D && !isCube) || faces.size() < (isCube ? 6 : 1) ||
        width <= 0 || height <= 0 || (isCube && width != height)) {
        pwarn("Metal texture: type %d with %d images of %dx%d cannot be created",
              (int)type, (int)faces.size(), width, height);
        return;
    }

    id <MTLDevice> device = driver.getDevice();
    VROMetalTexelLayout layout;
    if (!layoutForFormat(format, sRGB, device, &layout)) {
        pwarn("Metal texture: this GPU cannot sample format %d", (int)format);
        return;
    }

    // Which levels the data holds, and which the GPU is to build.
    int maxLevels = 1;
    for (int size = std::max(width, height); size > 1; size >>= 1) {
        maxLevels++;
    }
    const bool compressed = layout.blockDimension > 1;
    const bool buildLevels = mipmapMode == VROMipmapMode::Runtime && !compressed && maxLevels > 1;
    int levels = 1;
    if (buildLevels) {
        levels = maxLevels;
    }
    else if (mipmapMode == VROMipmapMode::Pregenerated && !mipSizes.empty()) {
        levels = std::min((int)mipSizes.size(), maxLevels);
    }

    MTLTextureDescriptor *descriptor = [[MTLTextureDescriptor alloc] init];
    descriptor.textureType = isCube ? MTLTextureTypeCube : MTLTextureType2D;
    descriptor.pixelFormat = layout.pixelFormat;
    descriptor.width  = width;
    descriptor.height = height;
    descriptor.mipmapLevelCount = levels;
    descriptor.usage = MTLTextureUsageShaderRead;
    _texture = [device newTextureWithDescriptor:descriptor];
    [descriptor release];
    if (!_texture) {
        pwarn("Metal texture: could not allocate %dx%d in format %d", width, height, (int)format);
        return;
    }

    for (int slice = 0; slice < (isCube ? 6 : 1); slice++) {
        VROMetalTexels texels;
        if (!readTexels(format, faces[slice], width, height, layout, &texels)) {
            pwarn("Metal texture: the data for image %d is too short for %dx%d in format %d",
                  slice, width, height, (int)format);
            releaseTexture();
            return;
        }
        // Levels are packed back to back. mipSizes gives each one's length.
        size_t offset = 0;
        for (int level = 0; level < (buildLevels ? 1 : levels); level++) {
            const int levelWidth  = std::max(1, width >> level);
            const int levelHeight = std::max(1, height >> level);
            const size_t bytesPerImage = layout.bytesPerImage(levelWidth, levelHeight);
            if (offset + bytesPerImage > texels.length) {
                // Sampling must stop at the last level that arrived.
                pwarn("Metal texture: the data ends before mip level %d; truncating the chain", level);
                id <MTLTexture> truncated =
                    [_texture newTextureViewWithPixelFormat:layout.pixelFormat
                                                textureType:_texture.textureType
                                                     levels:NSMakeRange(0, level)
                                                     slices:NSMakeRange(0, isCube ? 6 : 1)];
                releaseTexture();
                _texture = truncated;
                levels = level;
                break;
            }
            [_texture replaceRegion:MTLRegionMake2D(0, 0, levelWidth, levelHeight)
                        mipmapLevel:level
                              slice:slice
                          withBytes:texels.bytes + offset
                        bytesPerRow:layout.bytesPerRow(levelWidth)
                      bytesPerImage:bytesPerImage];
            offset += (level < (int)mipSizes.size()) ? mipSizes[level] : bytesPerImage;
        }
    }

    if (buildLevels) {
        // Waited for: the frame that samples this texture may be encoded on the host's own
        // queue, and Metal orders work only within one queue.
        id <MTLCommandBuffer> commandBuffer = [driver.getCommandQueue() commandBuffer];
        id <MTLBlitCommandEncoder> blit = [commandBuffer blitCommandEncoder];
        [blit generateMipmapsForTexture:_texture];
        [blit endEncoding];
        [commandBuffer commit];
        [commandBuffer waitUntilCompleted];
    }
}

VROTextureSubstrateMetal::~VROTextureSubstrateMetal() {
    invalidateSampler();
    releaseTexture();
    ALLOCATION_TRACKER_SUB(TextureSubstrates, 1);
}

void VROTextureSubstrateMetal::releaseTexture() {
    if (_ownsTexture) {
        [_texture release];
    }
    _texture = nil;
    if (_backing) {
        CFRelease(_backing);
        _backing = nullptr;
    }
}

void VROTextureSubstrateMetal::updateR32FData(const float *data, int width, int height) {
    if (!data || _texture == nil || _texture.pixelFormat != MTLPixelFormatR32Float ||
        (int)_texture.width != width || (int)_texture.height != height) {
        pwarn("Metal texture: ignored an R32F update that does not match the texture");
        return;
    }
    [_texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
                mipmapLevel:0
                  withBytes:data
                bytesPerRow:(size_t)width * sizeof(float)];
}

namespace {

MTLSamplerAddressMode toMetalAddressMode(VROWrapMode mode) {
    switch (mode) {
        case VROWrapMode::Clamp:          return MTLSamplerAddressModeClampToEdge;
        case VROWrapMode::Repeat:         return MTLSamplerAddressModeRepeat;
        case VROWrapMode::Mirror:         return MTLSamplerAddressModeMirrorRepeat;
        // The edge, as in VROTextureSubstrateOpenGL: OpenGL ES 3.0 has no border colour.
        case VROWrapMode::ClampToBorder:  return MTLSamplerAddressModeClampToEdge;
    }
    return MTLSamplerAddressModeRepeat;
}

// None reads as Nearest, the same as VROTextureSubstrateOpenGL::convertMagFilter.
MTLSamplerMinMagFilter toMetalFilter(VROFilterMode mode) {
    return mode == VROFilterMode::Linear ? MTLSamplerMinMagFilterLinear
                                         : MTLSamplerMinMagFilterNearest;
}

// None means no mipmapping: the glTF loader returns it for the NEAREST and
// LINEAR min filters, and GL then samples level 0 only.
MTLSamplerMipFilter toMetalMipFilter(VROFilterMode mode) {
    switch (mode) {
        case VROFilterMode::None:    return MTLSamplerMipFilterNotMipmapped;
        case VROFilterMode::Nearest: return MTLSamplerMipFilterNearest;
        case VROFilterMode::Linear:  return MTLSamplerMipFilterLinear;
    }
    return MTLSamplerMipFilterLinear;
}

}  // namespace

void VROTextureSubstrateMetal::setSamplerModes(VROWrapMode wrapS, VROWrapMode wrapT,
                                               VROFilterMode minFilter, VROFilterMode magFilter,
                                               VROFilterMode mipFilter) {
    _wrapS = wrapS;
    _wrapT = wrapT;
    _minFilter = minFilter;
    _magFilter = magFilter;
    _mipFilter = mipFilter;
    invalidateSampler();
}

void VROTextureSubstrateMetal::updateWrapMode(VROWrapMode wrapModeS, VROWrapMode wrapModeT) {
    _wrapS = wrapModeS;
    _wrapT = wrapModeT;
    invalidateSampler();
}

void VROTextureSubstrateMetal::invalidateSampler() {
    [_sampler release];
    _sampler = nil;
}

id <MTLSamplerState> VROTextureSubstrateMetal::getSampler() {
    if (_sampler != nil || _texture == nil) {
        return _sampler;
    }
    MTLSamplerDescriptor *descriptor = [[MTLSamplerDescriptor alloc] init];
    descriptor.sAddressMode = toMetalAddressMode(_wrapS);
    descriptor.tAddressMode = toMetalAddressMode(_wrapT);
    // Cube maps sample with a direction; r only matters there.
    descriptor.rAddressMode = toMetalAddressMode(_wrapT);
    descriptor.minFilter = toMetalFilter(_minFilter);
    descriptor.magFilter = toMetalFilter(_magFilter);
    // A texture without mips ignores the mip filter, so this needs no check
    // against mipmapLevelCount.
    descriptor.mipFilter = toMetalMipFilter(_mipFilter);
    descriptor.normalizedCoordinates = YES;
    _sampler = [[_texture device] newSamplerStateWithDescriptor:descriptor];
    [descriptor release];
    return _sampler;
}

#endif

