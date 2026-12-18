//
//  VROYuvImageConverter.h
//  Viro
//
//  Copyright © 2018 Viro Media. All rights reserved.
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

#ifndef ANDROID_VROYUVIMAGECONVERTER_H
#define ANDROID_VROYUVIMAGECONVERTER_H

#include <stdint.h>
#include "ARCore_API.h"

// A YUV_420_888 image's planes and crop rectangle, as ARCore hands them out; the
// planes may be a copy that outlives the arcore::Image.
struct VROYuvPlanes {
    const uint8_t *y = nullptr;
    const uint8_t *plane1 = nullptr;
    const uint8_t *plane2 = nullptr;
    int32_t yStride = 0;
    int32_t uvStride = 0;
    int32_t uvPixelStride = 0;
    int left = 0, right = 0, bottom = 0, top = 0;
};

class VROYuvImageConverter {
public:

    // Reads the image's planes, strides and crop rectangle; false unless it has 3 planes.
    static bool getPlanes(arcore::Image *image, VROYuvPlanes *planes);
    static void convertImage(const VROYuvPlanes &planes, uint8_t *data);
    static void convertImage90(const VROYuvPlanes &planes, uint8_t *data);
    static void convertImage180(const VROYuvPlanes &planes, uint8_t *data);
    static void convertImage270(const VROYuvPlanes &planes, uint8_t *data);

    // Converts the given arcore::Image from YCbCr to RGBA.
    // Conversion rotation amounts are counterclockwise
    static void convertImage(arcore::Image *image, uint8_t *data);
    static void convertImage90(arcore::Image *image, uint8_t *data);
    static void convertImage180(arcore::Image *image, uint8_t *data);
    static void convertImage270(arcore::Image *image, uint8_t *data);

};


#endif //ANDROID_VROYUVIMAGECONVERTER_H
