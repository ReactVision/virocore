//
//  VROGlyphAtlasMetal.cpp
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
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

#include "VROGlyphAtlasMetal.h"
#if VRO_METAL

#include "VROLog.h"
#include "VROTexture.h"
#include "VROTextureSubstrateMetal.h"
#include "VRODriverMetal.h"
#include "VROMath.h"

static const int kGlyphAtlasTextureSize = 512;
static const int kGlyphPadding = 8;

VROGlyphAtlasMetal::VROGlyphAtlasMetal(bool isOutline) :
    _texture2D(nil) {
    _outline = isOutline;
    // White everywhere, so that the text's colour comes from the material's diffuse colour.
    // The alpha of each texel carries the coverage of the glyphs.
    _bitmap.assign(4 * kGlyphAtlasTextureSize * kGlyphAtlasTextureSize, 255);
    for (size_t i = 3; i < _bitmap.size(); i += 4) {
        _bitmap[i] = 0;
    }
}

VROGlyphAtlasMetal::~VROGlyphAtlasMetal() {
    [_texture2D release];
}

int VROGlyphAtlasMetal::getSize() const {
    return kGlyphAtlasTextureSize;
}

bool VROGlyphAtlasMetal::glyphWillFit(FT_Bitmap &bitmap, VROAtlasLocation *outLocation) {
    int texWidth  = bitmap.width;
    int texHeight = bitmap.rows;

    int minU = 0;
    int minV = 0;

    int rowWidthRemaining = kGlyphAtlasTextureSize - _occupiedU;
    int columnHeightRemaining = kGlyphAtlasTextureSize - _occupiedBottomV;

    if (rowWidthRemaining < texWidth + kGlyphPadding) {
        // End of this row; is there room for a new one?
        if (columnHeightRemaining < texHeight + kGlyphPadding) {
            return false;
        } else {
            minU = kGlyphPadding;
            minV = _occupiedBottomV + kGlyphPadding;

            _occupiedU = minU + texWidth;
            _occupiedTopV = minV;
            _occupiedBottomV = minV + texHeight;
        }
    } else {
        // Enough horizontal room; check vertical.
        if (columnHeightRemaining < texHeight + kGlyphPadding) {
            return false;
        } else {
            minU = _occupiedU + kGlyphPadding;
            minV = _occupiedTopV;

            _occupiedU = minU + texWidth;
            _occupiedBottomV = fmax(_occupiedBottomV, minV + texHeight);
        }
    }

    outLocation->minU = minU;
    outLocation->maxU = minU + texWidth;
    outLocation->minV = minV;
    outLocation->maxV = minV + texHeight;

    return true;
}

void VROGlyphAtlasMetal::write(FT_Bitmap &bitmap, const VROAtlasLocation &location,
                               std::shared_ptr<VRODriver> driver) {
    int texWidth  = bitmap.width;
    int texHeight = bitmap.rows;

    int minU = location.minU;
    int minV = location.minV;

    for (int j = 0; j < texHeight; j++) {
        for (int i = 0; i < texWidth; i++) {
            _bitmap[4 * (minU + i + (j + minV) * kGlyphAtlasTextureSize) + 3] = bitmap.buffer[i + bitmap.width * j];
        }
    }
}

void VROGlyphAtlasMetal::refreshTexture(std::shared_ptr<VRODriver> driver) {
    VRODriverMetal *metal = dynamic_cast<VRODriverMetal *>(driver.get());
    if (!metal) {
        return;
    }
    id <MTLDevice> device = metal->getDevice();
    if (!device) {
        return;
    }

    const bool isNew = (_texture2D == nil);
    if (isNew) {
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
        descriptor.textureType = MTLTextureType2D;
        // The OpenGL path uploads two channels and swizzles them into (l, l, l, a). Not
        // every Mac's GPU can swizzle a texture, so here all four are in the bitmap.
        descriptor.pixelFormat = MTLPixelFormatRGBA8Unorm;
        descriptor.width  = kGlyphAtlasTextureSize;
        descriptor.height = kGlyphAtlasTextureSize;
        // Text is minified far more often than magnified, so the mip chain matters;
        // 512 -> 1 is ten levels.
        int levels = 1;
        int dimension = kGlyphAtlasTextureSize;
        while (dimension > 1) { dimension >>= 1; levels++; }
        descriptor.mipmapLevelCount = levels;
        descriptor.usage = MTLTextureUsageShaderRead;
        // The storage mode stays at its default, which the CPU can write to refresh level 0
        // in place as new glyphs are packed in: shared, or managed on a Mac with an Intel
        // processor, where textures cannot be shared.

        _texture2D = [device newTextureWithDescriptor:descriptor];
        [descriptor release];

        if (!_texture2D) {
            pinfo("VROGlyphAtlasMetal: could not allocate a %dx%d glyph atlas texture",
                  kGlyphAtlasTextureSize, kGlyphAtlasTextureSize);
            return;
        }
    }

    MTLRegion region = MTLRegionMake2D(0, 0, kGlyphAtlasTextureSize, kGlyphAtlasTextureSize);
    [_texture2D replaceRegion:region
                  mipmapLevel:0
                    withBytes:_bitmap.data()
                  bytesPerRow:kGlyphAtlasTextureSize * 4];

    // Regenerate the mip chain. Unlike glGenerateMipmap this needs a command buffer, and
    // it has to complete before the atlas is sampled — the glyph is typically drawn on the
    // very next frame, so this waits rather than letting the first frame sample garbage.
    id <MTLCommandQueue> queue = metal->getCommandQueue();
    if (queue) {
        id <MTLCommandBuffer> commandBuffer = [queue commandBuffer];
        id <MTLBlitCommandEncoder> blit = [commandBuffer blitCommandEncoder];
        [blit generateMipmapsForTexture:_texture2D];
        [blit endEncoding];
        [commandBuffer commit];
        [commandBuffer waitUntilCompleted];
    }

    if (isNew) {
        std::unique_ptr<VROTextureSubstrate> substrate =
            std::unique_ptr<VROTextureSubstrateMetal>(new VROTextureSubstrateMetal(_texture2D));
        _texture = std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                                VROTextureInternalFormat::RGBA8,
                                                std::move(substrate));
    }
}

#endif  // VRO_METAL
