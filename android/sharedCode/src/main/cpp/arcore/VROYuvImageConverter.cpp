//
//  VROYuvImageConverter.cpp
//  Viro
//
//  Created by Raj Advani on 4/9/18.
//  Copyright © 2018 Viro Media. All rights reserved.
//

// This file is modified from Image_Reader.cpp from
// https://github.com/sjfricke/OpenCV-NDK/blob/master/OpenCV-NDK/sharedCode/src/main/cpp/Image_Reader.cpp

/*
 * Copyright (C) 2017 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "VROYuvImageConverter.h"
#include "ARCore_API.h"
#include "VROLog.h"
#include <algorithm>

static const int kMaxChannelValue = 262143;
// Per-frame diagnostic logging on the camera-image conversion path. Off in release —
// fires on every malformed camera frame and floods logcat.
static const bool kDebugYuvConvert = false;

static inline uint32_t YUV2RGB(int nY, int nU, int nV) {
    nY -= 16;
    nU -= 128;
    nV -= 128;
    if (nY < 0) nY = 0;

    // This is the floating point equivalent. We do the conversion in integer
    // because some Android devices do not have floating point in hardware.
    // nR = (int)(1.164 * nY + 1.596 * nV);
    // nG = (int)(1.164 * nY - 0.813 * nV - 0.391 * nU);
    // nB = (int)(1.164 * nY + 2.018 * nU);

    int nR = (int)(1192 * nY + 1634 * nV);
    int nG = (int)(1192 * nY - 833 * nV - 400 * nU);
    int nB = (int)(1192 * nY + 2066 * nU);

    nR = std::min(kMaxChannelValue, std::max(0, nR));
    nG = std::min(kMaxChannelValue, std::max(0, nG));
    nB = std::min(kMaxChannelValue, std::max(0, nB));

    nR = (nR >> 10) & 0xff;
    nG = (nG >> 10) & 0xff;
    nB = (nB >> 10) & 0xff;

    return 0xff000000 | (nR << 16) | (nG << 8) | nB;
}

// plane1 and plane2 are the image's planes 1 and 2 as ARCore numbers them. The loops
// below read plane 1 as "V" and plane 2 as "U" and write the result as BGRA bytes;
// the two swaps cancel, so do not correct one without the other.
bool VROYuvImageConverter::getPlanes(arcore::Image *image, VROYuvPlanes *planes) {
    int numPlanes = image->getNumberOfPlanes();
    if (numPlanes != 3) {
        if (kDebugYuvConvert) pwarn("Cannot convert YCbCr image data to RGBA: detected %d planes instead of 3", numPlanes);
        return false;
    }
    image->getCropRect(&planes->left, &planes->right, &planes->bottom, &planes->top);
    planes->yStride = image->getPlaneRowStride(0);
    planes->uvStride = image->getPlaneRowStride(1);
    planes->uvPixelStride = image->getPlanePixelStride(1);
    int32_t len;
    image->getPlaneData(0, &planes->y, &len);
    image->getPlaneData(1, &planes->plane1, &len);
    image->getPlaneData(2, &planes->plane2, &len);
    return true;
}

void VROYuvImageConverter::convertImage(arcore::Image *image, uint8_t *data) {
    VROYuvPlanes planes;
    if (getPlanes(image, &planes)) {
        convertImage(planes, data);
    }
}

void VROYuvImageConverter::convertImage90(arcore::Image *image, uint8_t *data) {
    VROYuvPlanes planes;
    if (getPlanes(image, &planes)) {
        convertImage90(planes, data);
    }
}

void VROYuvImageConverter::convertImage180(arcore::Image *image, uint8_t *data) {
    VROYuvPlanes planes;
    if (getPlanes(image, &planes)) {
        convertImage180(planes, data);
    }
}

void VROYuvImageConverter::convertImage270(arcore::Image *image, uint8_t *data) {
    VROYuvPlanes planes;
    if (getPlanes(image, &planes)) {
        convertImage270(planes, data);
    }
}

void VROYuvImageConverter::convertImage(const VROYuvPlanes &planes, uint8_t *data) {
    int left = planes.left, right = planes.right, bottom = planes.bottom, top = planes.top;
    int32_t yStride = planes.yStride, uvStride = planes.uvStride, uvPixelStride = planes.uvPixelStride;
    const uint8_t *yPixel = planes.y, *vPixel = planes.plane1, *uPixel = planes.plane2;

    int32_t height = bottom - top;
    int32_t width = right - left;

    uint32_t *out = (uint32_t *) data;
    for (int32_t y = 0; y < height; y++) {
        const uint8_t *pY = yPixel + yStride * (y + top) + left;

        int32_t uv_row_start = uvStride * ((y + top) >> 1);
        const uint8_t *pU = uPixel + uv_row_start + (left >> 1);
        const uint8_t *pV = vPixel + uv_row_start + (left >> 1);

        for (int32_t x = 0; x < width; x++) {
            const int32_t uv_offset = (x >> 1) * uvPixelStride;
            out[x] = YUV2RGB(pY[x], pU[uv_offset], pV[uv_offset]);
        }
        out += width; // width is the int32_t stride
    }
}

void VROYuvImageConverter::convertImage90(const VROYuvPlanes &planes, uint8_t *data) {
    int left = planes.left, right = planes.right, bottom = planes.bottom, top = planes.top;
    int32_t yStride = planes.yStride, uvStride = planes.uvStride, uvPixelStride = planes.uvPixelStride;
    const uint8_t *yPixel = planes.y, *vPixel = planes.plane1, *uPixel = planes.plane2;

    int32_t height = bottom - top;
    int32_t width = right - left;

    uint32_t *out = (uint32_t *) data;
    out += height - 1;
    for (int32_t y = 0; y < height; y++) {
        const uint8_t *pY = yPixel + yStride * (y + top) + left;

        int32_t uv_row_start = uvStride * ((y + top) >> 1);
        const uint8_t *pU = uPixel + uv_row_start + (left >> 1);
        const uint8_t *pV = vPixel + uv_row_start + (left >> 1);

        for (int32_t x = 0; x < width; x++) {
            const int32_t uv_offset = (x >> 1) * uvPixelStride;
            // [x, y]--> [-y, x]
            out[x * height] = YUV2RGB(pY[x], pU[uv_offset], pV[uv_offset]);
        }
        out -= 1;  // move to the next column
    }
}

void VROYuvImageConverter::convertImage180(const VROYuvPlanes &planes, uint8_t *data) {
    int left = planes.left, right = planes.right, bottom = planes.bottom, top = planes.top;
    int32_t yStride = planes.yStride, uvStride = planes.uvStride, uvPixelStride = planes.uvPixelStride;
    const uint8_t *yPixel = planes.y, *vPixel = planes.plane1, *uPixel = planes.plane2;

    int32_t height = bottom - top;
    int32_t width = right - left;

    uint32_t *out = (uint32_t *) data;
    out += (height - 1) * width;
    for (int32_t y = 0; y < height; y++) {
        const uint8_t *pY = yPixel + yStride * (y + top) + left;

        int32_t uv_row_start = uvStride * ((y + top) >> 1);
        const uint8_t *pU = uPixel + uv_row_start + (left >> 1);
        const uint8_t *pV = vPixel + uv_row_start + (left >> 1);

        for (int32_t x = 0; x < width; x++) {
            const int32_t uv_offset = (x >> 1) * uvPixelStride;
            // mirror image since we are using front camera
            out[width - 1 - x] = YUV2RGB(pY[x], pU[uv_offset], pV[uv_offset]);
        }
        out -= width;
    }
}

void VROYuvImageConverter::convertImage270(const VROYuvPlanes &planes, uint8_t *data) {
    int left = planes.left, right = planes.right, bottom = planes.bottom, top = planes.top;
    int32_t yStride = planes.yStride, uvStride = planes.uvStride, uvPixelStride = planes.uvPixelStride;
    const uint8_t *yPixel = planes.y, *vPixel = planes.plane1, *uPixel = planes.plane2;

    int32_t height = bottom - top;
    int32_t width = right - left;

    uint32_t *out = (uint32_t *) data;
    for (int32_t y = 0; y < height; y++) {
        const uint8_t *pY = yPixel + yStride * (y + top) + left;

        int32_t uv_row_start = uvStride * ((y + top) >> 1);
        const uint8_t *pU = uPixel + uv_row_start + (left >> 1);
        const uint8_t *pV = vPixel + uv_row_start + (left >> 1);

        for (int32_t x = 0; x < width; x++) {
            const int32_t uv_offset = (x >> 1) * uvPixelStride;
            out[(width - 1 - x) * height] = YUV2RGB(pY[x], pU[uv_offset], pV[uv_offset]);
        }
        out += 1;  // move to the next column
    }
}
