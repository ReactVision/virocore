//
//  VROARFrameiOS.cpp
//  ViroKit
//
//  Created by Raj Advani on 6/6/17.
//  Copyright © 2017 Viro Media. All rights reserved.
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

#include "VROCameraImage.h"
#include "Availability.h"
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110000
#include "VROARFrameiOS.h"
#include "VROARSessioniOS.h"
#include "VROARAnchoriOS.h"
#include "VROARCameraiOS.h"
#include "VROVideoTextureCache.h"
#include "VROTextureSubstrate.h"
#include "VROConvert.h"
#include "VROVector4f.h"
#include "VROARHitTestResult.h"
#include "VROARHitTestResultiOS.h"
#include "VROLight.h"
#include "VROCameraTexture.h"
#include "VROTexture.h"
#include "VROData.h"
#include "VROFieldOfView.h"
#include "VROARDepthMesh.h"
#include "VROMonocularDepthEstimator.h"
#include <algorithm>

VROARFrameiOS::VROARFrameiOS(ARFrame *frame, VROViewport viewport, VROCameraOrientation orientation,
                             std::shared_ptr<VROARSessioniOS> session) :
    _frame(frame),
    _viewport(viewport),
    _orientation(orientation),
    _session(session) {

    _camera = std::make_shared<VROARCameraiOS>(frame.camera, orientation);
    for (ARAnchor *anchor in frame.anchors) {
        // Try to get the existing anchor from the session's anchor map first
        // This ensures we use anchors with properly set IDs that can be used for cloud anchors
        std::shared_ptr<VROARAnchor> vAnchor = session->getAnchorForNative(anchor);
        if (vAnchor) {
            _anchors.push_back(vAnchor);
        } else {
            // Fallback: create a new anchor (this shouldn't normally happen for tracked anchors)
            auto newAnchor = std::make_shared<VROARAnchoriOS>(anchor);
            newAnchor->setId(std::string([anchor.identifier.UUIDString UTF8String]));
            _anchors.push_back(newAnchor);
        }
    }
}

VROARFrameiOS::~VROARFrameiOS() {
    
}

CVPixelBufferRef VROARFrameiOS::getImage() const {
    return _frame.capturedImage;
}

CGImagePropertyOrientation VROARFrameiOS::getImageOrientation() const {
    switch (_orientation) {
        case VROCameraOrientation::Portrait:
            return kCGImagePropertyOrientationRight;
        case VROCameraOrientation::PortraitUpsideDown:
            return kCGImagePropertyOrientationLeft;
        case VROCameraOrientation::LandscapeRight:
            return kCGImagePropertyOrientationUp;
        case VROCameraOrientation::LandscapeLeft:
            return kCGImagePropertyOrientationDown;
    }
    return kCGImagePropertyOrientationRight;
}

double VROARFrameiOS::getTimestamp() const {
    return _frame.timestamp;
}

const std::shared_ptr<VROARCamera> &VROARFrameiOS::getCamera() const {
    return _camera;
}

ARHitTestResultType convertResultTypes(std::set<VROARHitTestResultType> types) {
    ARHitTestResultType type = 0;
    for (VROARHitTestResultType t : types) {
        if (t == VROARHitTestResultType::ExistingPlaneUsingExtent) {
            type |= ARHitTestResultTypeExistingPlaneUsingExtent;
        }
        else if (t == VROARHitTestResultType::ExistingPlane) {
            type |= ARHitTestResultTypeExistingPlane;
        }
        else if (t == VROARHitTestResultType::EstimatedHorizontalPlane) {
            type |= ARHitTestResultTypeEstimatedHorizontalPlane;
        }
        else if (t == VROARHitTestResultType::FeaturePoint) {
            type |= ARHitTestResultTypeFeaturePoint;
        }
    }
    
    return type;
}

VROARHitTestResultType convertResultType(ARHitTestResultType type) {
    if (type == ARHitTestResultTypeExistingPlaneUsingExtent) {
        return VROARHitTestResultType::ExistingPlaneUsingExtent;
    }
    else if (type == ARHitTestResultTypeExistingPlane) {
        return VROARHitTestResultType::ExistingPlane;
    }
    else if (type == ARHitTestResultTypeEstimatedHorizontalPlane) {
        return VROARHitTestResultType::EstimatedHorizontalPlane;
    }
    else if (type == ARHitTestResultTypeFeaturePoint) {
        return VROARHitTestResultType::FeaturePoint;
    }
    else {
        pabort();
    }
}

std::vector<std::shared_ptr<VROARHitTestResult>> VROARFrameiOS::hitTest(int x, int y, std::set<VROARHitTestResultType> types) {
    /*
     Convert from viewport space to camera image space.
     */
    VROMatrix4f viewportSpaceToCameraImageSpace = getViewportToCameraImageTransform();
    VROVector3f pointViewport(x / (float)_viewport.getWidth(), y / (float)_viewport.getHeight());
    VROVector3f pointCameraImage = viewportSpaceToCameraImageSpace.multiply(pointViewport);
    
    /*
     Perform the ARKit hit test.
     */
    CGPoint point = CGPointMake(pointCameraImage.x, pointCameraImage.y);
    ARHitTestResultType typesAR = convertResultTypes(types);
    NSArray<ARHitTestResult *> *results = [_frame hitTest:point types:typesAR];
    
    /*
     Convert the results to VROARHitTestResult objects.
     */
    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    std::vector<std::shared_ptr<VROARHitTestResult>> vResults;
    for (ARHitTestResult *result in results) {
        std::shared_ptr<VROARAnchor> vAnchor;
        if (session && result.anchor) {
            vAnchor = session->getAnchorForNative(result.anchor);
        }

        std::shared_ptr<VROARHitTestResult> vResult = std::make_shared<VROARHitTestResultiOS>(convertResultType(result.type), vAnchor, result.distance,
                                   VROConvert::toMatrix4f(result.worldTransform),
                                   VROConvert::toMatrix4f(result.localTransform),
                                   result,
                                   session);
        vResults.push_back(vResult);
    }

    // Synthesize an authoritative DepthPoint from the depth map, when available.
    //
    // Previously this code sampled ONE depth value at the tapped screen point and
    // stamped it onto every ARKit result (feature points + estimated planes), then
    // relabeled them all as DepthPoint. Those results keep ARKit's own positions, so a
    // single tap produced multiple "DepthPoint"s at unrelated distances that all shared
    // one depth sample — the depth map never actually positioned anything.
    //
    // Instead, unproject the tapped ray to the sampled metric depth and return a single
    // DepthPoint whose position is genuinely derived from the depth map. ARKit's native
    // results are left with their true types (FeaturePoint / plane).
    std::shared_ptr<VROTexture> depthTexture = getDepthTexture();
    if (depthTexture && hasDepthData()) {
        // Determine depth source.
        std::string depthSource;
        bool preferMonocular = session && session->isPreferMonocularDepth();
        if (preferMonocular) {
            depthSource = "monocular";
        } else if (hasLiDARDepth()) {
            depthSource = "lidar";
        } else {
            depthSource = "monocular";
        }

        // Sample depth + confidence ONCE at the tapped screen point. The depth UV
        // depends only on the tap location, not on any individual ARKit result.
        VROMatrix4f depthTransform = getDepthTextureTransform();
        VROVector3f screenPoint(pointViewport.x, pointViewport.y, 0.0f);
        VROVector3f depthUV = depthTransform.multiply(screenPoint);
        float depthValue = sampleDepthTextureAtUV(depthTexture, depthUV.x, depthUV.y);

        float confidence = -1.0f;
        if (depthSource == "lidar") {
            // Sample ARKit's confidenceMap (ARConfidenceLevel), NOT the depth map.
            // sampleDepthTextureAtUV() always reads sceneDepth.depthMap regardless of the
            // texture passed, so using it for confidence returned the depth value (#depthConfidence).
            confidence = sampleConfidenceAtUV(depthUV.x, depthUV.y);
        } else { // monocular
            auto est = session ? session->getMonocularDepthEstimator() : nullptr;
            if (est) {
                confidence = est->sampleConfidenceAtDepthUV(depthUV.x, depthUV.y);
            }
        }

        if (depthValue > 0.0f) {
            // Gate on confidence (confidence < 0 means "unknown" → trust the depth).
            bool depthTrusted;
            if (depthSource == "lidar") {
                depthTrusted = (confidence < 0.0f || confidence > 0.3f);
            } else { // monocular
                auto est = session ? session->getMonocularDepthEstimator() : nullptr;
                float threshold = est ? est->getHitTestConfidenceThreshold() : 0.0f;
                depthTrusted = (confidence < 0.0f || confidence > threshold);
            }

            VROVector3f worldPos;
            if (depthTrusted && unprojectToWorld(pointCameraImage, depthValue, worldPos)) {
                VROMatrix4f worldTransform;
                worldTransform.toIdentity();
                worldTransform.translate(worldPos);

                VROVector3f cameraPos(_frame.camera.transform.columns[3][0],
                                      _frame.camera.transform.columns[3][1],
                                      _frame.camera.transform.columns[3][2]);
                float distance = worldPos.distance(cameraPos);

                std::shared_ptr<VROARHitTestResult> depthResult =
                    std::make_shared<VROARHitTestResultiOS>(
                        VROARHitTestResultType::DepthPoint, nullptr, distance,
                        worldTransform, worldTransform, nil, session);
                depthResult->setDepthData(depthValue, confidence, depthSource);

                // The depth-derived result is authoritative: return it first.
                vResults.insert(vResults.begin(), depthResult);
            }
        }
    } else {
        if (!depthTexture) {
            pwarn("No depth texture available for hit test enhancement");
        } else if (!hasDepthData()) {
            pwarn("Frame reports no depth data available");
        }
    }

    return vResults;
}

bool VROARFrameiOS::unprojectToWorld(VROVector3f cameraImagePoint, float depthMeters,
                                     VROVector3f &outWorld) const {
    if (depthMeters <= 0.0f || !_frame) {
        return false;
    }

    // ARKit intrinsics are defined in camera-image pixel space:
    //   fx  0  cx
    //    0 fy  cy
    //    0  0   1
    matrix_float3x3 intrinsics = _frame.camera.intrinsics;
    float fx = intrinsics.columns[0][0];
    float fy = intrinsics.columns[1][1];
    float cx = intrinsics.columns[2][0];
    float cy = intrinsics.columns[2][1];

    CGSize imageRes = _frame.camera.imageResolution;
    float imgW = (float)imageRes.width;
    float imgH = (float)imageRes.height;
    if (imgW <= 0.0f || imgH <= 0.0f || fx == 0.0f || fy == 0.0f) {
        return false;
    }

    // Camera-image pixel of the tapped point. cameraImagePoint is normalized [0,1] in
    // ARKit's landscape image space — the same space passed to [ARFrame hitTest:].
    float px = cameraImagePoint.x * imgW;
    float py = cameraImagePoint.y * imgH;

    // Pinhole unprojection. depthMeters is the perpendicular (optical-axis) depth, so
    // the ray direction is scaled by depth directly. (Mirrors generateDepthMesh().)
    float camX = (px - cx) * depthMeters / fx;
    float camY = (py - cy) * depthMeters / fy;
    float camZ = depthMeters;

    // Depth-image convention (X-right, Y-down, Z-forward) → ARKit camera space
    // (X-right, Y-up, Z-backward): negate Y and Z.
    VROVector4f camPos(camX, -camY, -camZ, 1.0f);
    VROMatrix4f cameraToWorld = VROConvert::toMatrix4f(_frame.camera.transform);
    VROVector4f world = cameraToWorld.multiply(camPos);
    outWorld = VROVector3f(world.x, world.y, world.z);
    return true;
}

VROMatrix4f VROARFrameiOS::getViewportToCameraImageTransform() const {
    CGSize viewportSize = CGSizeMake(_viewport.getWidth()  / _viewport.getContentScaleFactor(),
                                     _viewport.getHeight() / _viewport.getContentScaleFactor());
    UIInterfaceOrientation orientation = VROConvert::toDeviceOrientation(_orientation);
    
    /*
     The display transform converts from the camera's image space (normalized image space) to
     viewport space for the given orientation and viewport. We can either apply this transform
     to *vertices* of the camera background (by modifying its projection matrix) or apply the
     *inverse* of this transform to the *texture coordinates* of the camera background. The
     two are equivalent. We do the latter, since our camera background uses a fixed orthographic
     projection.
     */
    CGAffineTransform transform = CGAffineTransformInvert([_frame displayTransformForOrientation:orientation viewportSize:viewportSize]);
    
    VROMatrix4f matrix;
    matrix[0] = transform.a;
    matrix[1] = transform.b;
    matrix[4] = transform.c;
    matrix[5] = transform.d;
    matrix[12] = transform.tx;
    matrix[13] = transform.ty;
    return matrix;
}

const std::vector<std::shared_ptr<VROARAnchor>> &VROARFrameiOS::getAnchors() const {
    return _anchors;
}

float VROARFrameiOS::getAmbientLightIntensity() const {
    return _frame.lightEstimate.ambientIntensity;
}

VROVector3f VROARFrameiOS::getAmbientLightColor() const {
    return VROLight::deriveRGBFromTemperature(_frame.lightEstimate.ambientColorTemperature);
}

std::shared_ptr<VROARPointCloud> VROARFrameiOS::getPointCloud() {
    if (_pointCloud) {
        return _pointCloud;
    }
    std::vector<VROVector4f> points;
    ARPointCloud *arPointCloud = _frame.rawFeaturePoints;
    for (int i = 0; i < arPointCloud.count; i++) {
        vector_float3 arPoint = arPointCloud.points[i];
        // the last value in the point is a "confidence" value from 0 to 1. Since
        // ARKit doesn't provide this, set it to 1.
        points.push_back(VROVector4f(arPoint.x, arPoint.y, arPoint.z, 1));
    }

    std::vector<uint64_t> identifiers(arPointCloud.identifiers, arPointCloud.identifiers + arPointCloud.count);

    _pointCloud = std::make_shared<VROARPointCloud>(points, identifiers);
    return _pointCloud;
}

bool VROARFrameiOS::getCameraImageY(const uint8_t** data, int* width, int* height) {
    if (!_lumaData.empty()) {
        *data = _lumaData.data(); *width = _lumaW; *height = _lumaH;
        return true;
    }
    CVPixelBufferRef buf = _frame.capturedImage;
    if (!buf) return false;
    CVPixelBufferLockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    const uint8_t* src = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(buf, 0);
    size_t w = CVPixelBufferGetWidthOfPlane(buf, 0);
    size_t h = CVPixelBufferGetHeightOfPlane(buf, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(buf, 0);
    if (src && w > 0 && h > 0) {
        _lumaW = (int)w; _lumaH = (int)h;
        _lumaData.resize(w * h);
        for (size_t row = 0; row < h; ++row)
            memcpy(_lumaData.data() + row * w, src + row * stride, w);
    }
    CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    if (_lumaData.empty()) return false;
    *data = _lumaData.data(); *width = _lumaW; *height = _lumaH;
    return true;
}

bool VROARFrameiOS::copyCameraImage(VROCameraImageYUV *out) {
    CVPixelBufferRef buf = _frame.capturedImage;
    if (!buf || CVPixelBufferGetPlaneCount(buf) < 2) return false;
    CVPixelBufferLockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    const uint8_t *y = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(buf, 0);
    const uint8_t *uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(buf, 1);
    if (y && uv) {
        out->width = (int)CVPixelBufferGetWidthOfPlane(buf, 0);
        out->height = (int)CVPixelBufferGetHeightOfPlane(buf, 0);
        out->chromaWidth = (int)CVPixelBufferGetWidthOfPlane(buf, 1);
        out->chromaHeight = (int)CVPixelBufferGetHeightOfPlane(buf, 1);
        int uvStride = (int)CVPixelBufferGetBytesPerRowOfPlane(buf, 1);
        VROCameraImageYUV::copyPlane(y, out->width, out->height, (int)CVPixelBufferGetBytesPerRowOfPlane(buf, 0), 1, out->y);
        VROCameraImageYUV::copyPlane(uv, out->chromaWidth, out->chromaHeight, uvStride, 2, out->u);
        VROCameraImageYUV::copyPlane(uv + 1, out->chromaWidth, out->chromaHeight, uvStride, 2, out->v);
    }
    CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    return !out->y.empty() && !out->u.empty();
}

int VROARFrameiOS::getCameraImageRotation() const {
    // Where the top of the screen is in the image; both have y pointing down.
    VROMatrix4f m = getViewportToCameraImageTransform();
    float x = -m[4], y = -m[5];
    if (fabsf(x) > fabsf(y)) {
        return x < 0 ? 90 : 270;
    }
    return y <= 0 ? 0 : 180;
}

bool VROARFrameiOS::hasDepthData() const {
    // Check for LiDAR depth first
    if (hasLiDARDepth()) {
        return true;
    }

    // Check for monocular depth estimation
    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    if (session) {
        auto depthEstimator = session->getMonocularDepthEstimator();
        if (depthEstimator && depthEstimator->isAvailable()) {
            return depthEstimator->getDepthTexture() != nullptr;
        }
    }

    return false;
}

bool VROARFrameiOS::hasLiDARDepth() const {
    if (@available(iOS 14.0, *)) {
        return _frame.sceneDepth != nil;
    }
    return false;
}

int VROARFrameiOS::getDepthImageWidth() const {
    if (@available(iOS 14.0, *)) {
        if (_frame.sceneDepth != nil) {
            return (int)CVPixelBufferGetWidth(_frame.sceneDepth.depthMap);
        }
    }
    return 0;
}

int VROARFrameiOS::getDepthImageHeight() const {
    if (@available(iOS 14.0, *)) {
        if (_frame.sceneDepth != nil) {
            return (int)CVPixelBufferGetHeight(_frame.sceneDepth.depthMap);
        }
    }
    return 0;
}

std::shared_ptr<VROTexture> VROARFrameiOS::getDepthTexture() {
    if (_depthTexture) {
        return _depthTexture;
    }

    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    bool preferMonocular = session && session->isPreferMonocularDepth();

    // If preferMonocular is true, skip LiDAR and go directly to monocular depth
    if (!preferMonocular) {
        // Priority 1: LiDAR depth from ARKit (highest quality)
        if (@available(iOS 14.0, *)) {
            ARDepthData *sceneDepth = _frame.sceneDepth;
            if (sceneDepth != nil) {
                CVPixelBufferRef depthMap = sceneDepth.depthMap;
                if (depthMap != nil) {
                    // Get the depth map dimensions
                    size_t width = CVPixelBufferGetWidth(depthMap);
                    size_t height = CVPixelBufferGetHeight(depthMap);

                    // Lock the buffer to access the data
                    CVPixelBufferLockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
                    void *baseAddress = CVPixelBufferGetBaseAddress(depthMap);

                    // The depth map is Float32 format
                    OSType formatType = CVPixelBufferGetPixelFormatType(depthMap);
                    if (formatType == kCVPixelFormatType_DepthFloat32 && baseAddress != nullptr) {
                        // Copy the depth data (we need to copy since the CVPixelBuffer will be released)
                        size_t dataSize = width * height * sizeof(float);
                        std::shared_ptr<VROData> depthData = std::make_shared<VROData>(baseAddress, dataSize, VRODataOwnership::Copy);
                        std::vector<std::shared_ptr<VROData>> dataVec = { depthData };

                        _depthTexture = std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                                                      VROTextureFormat::R32F,
                                                                      VROTextureInternalFormat::R32F,
                                                                      false, // not sRGB
                                                                      VROMipmapMode::None,
                                                                      dataVec,
                                                                      (int)width, (int)height,
                                                                      std::vector<uint32_t>());
                    }

                    CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);

                    if (_depthTexture) {
                        return _depthTexture;
                    }
                }
            }
        }
    }

    // Priority 2: Monocular depth estimation (fallback for non-LiDAR devices, or when preferred)
    if (session) {
        auto depthEstimator = session->getMonocularDepthEstimator();
        if (depthEstimator && depthEstimator->isAvailable()) {
            _depthTexture = depthEstimator->getDepthTexture();
            return _depthTexture;
        }
    }

    return nullptr;
}

std::shared_ptr<VROTexture> VROARFrameiOS::getDepthConfidenceTexture() {
    if (_depthConfidenceTexture) {
        return _depthConfidenceTexture;
    }

    if (@available(iOS 14.0, *)) {
        ARDepthData *sceneDepth = _frame.sceneDepth;
        if (sceneDepth == nil || sceneDepth.confidenceMap == nil) {
            return nullptr;
        }

        CVPixelBufferRef confidenceMap = sceneDepth.confidenceMap;
        size_t width = CVPixelBufferGetWidth(confidenceMap);
        size_t height = CVPixelBufferGetHeight(confidenceMap);

        CVPixelBufferLockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
        void *baseAddress = CVPixelBufferGetBaseAddress(confidenceMap);

        if (baseAddress != nullptr) {
            // Copy the confidence data
            size_t dataSize = width * height;
            std::shared_ptr<VROData> confidenceData = std::make_shared<VROData>(baseAddress, dataSize, VRODataOwnership::Copy);
            std::vector<std::shared_ptr<VROData>> dataVec = { confidenceData };

            _depthConfidenceTexture = std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                                                    VROTextureFormat::R8,
                                                                    VROTextureInternalFormat::R8,
                                                                    false, // not sRGB
                                                                    VROMipmapMode::None,
                                                                    dataVec,
                                                                    (int)width, (int)height,
                                                                    std::vector<uint32_t>());
        }

        CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
    }

    return _depthConfidenceTexture;
}

bool VROARFrameiOS::getDepthMap(VROARDepthMap *out) {
    if (!out) {
        return false;
    }
    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    bool preferMonocular = session && session->isPreferMonocularDepth();

    if (!preferMonocular) {
        if (@available(iOS 14.0, *)) {
            ARDepthData *sceneDepth = _frame.sceneDepth;
            CVPixelBufferRef depthMap = sceneDepth != nil ? sceneDepth.depthMap : nil;
            if (depthMap != nil &&
                CVPixelBufferGetPixelFormatType(depthMap) == kCVPixelFormatType_DepthFloat32) {
                size_t width = CVPixelBufferGetWidth(depthMap);
                size_t height = CVPixelBufferGetHeight(depthMap);

                CVPixelBufferLockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
                const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(depthMap);
                size_t rowBytes = CVPixelBufferGetBytesPerRow(depthMap);
                if (base != nullptr && width > 0 && height > 0) {
                    out->depth.resize(width * height);
                    for (size_t row = 0; row < height; ++row) {
                        memcpy(out->depth.data() + row * width, base + row * rowBytes, width * sizeof(float));
                    }
                }
                CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);

                if (!out->depth.empty()) {
                    out->width = (int)width;
                    out->height = (int)height;
                    out->source = "lidar";

                    // ARKit confidence is 0 (low), 1 (medium) or 2 (high).
                    CVPixelBufferRef confidenceMap = sceneDepth.confidenceMap;
                    out->confidence.clear();
                    if (confidenceMap != nil) {
                        size_t cw = CVPixelBufferGetWidth(confidenceMap);
                        size_t ch = CVPixelBufferGetHeight(confidenceMap);
                        CVPixelBufferLockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
                        const uint8_t *cbase = (const uint8_t *)CVPixelBufferGetBaseAddress(confidenceMap);
                        size_t crow = CVPixelBufferGetBytesPerRow(confidenceMap);
                        if (cbase != nullptr && cw > 0 && ch > 0) {
                            out->confidence.resize(cw * ch);
                            for (size_t y = 0; y < ch; ++y) {
                                const uint8_t *r = cbase + y * crow;
                                for (size_t x = 0; x < cw; ++x) {
                                    out->confidence[y * cw + x] = std::min<uint8_t>(r[x], 2) * 0.5f;
                                }
                            }
                            out->confidenceWidth = (int)cw;
                            out->confidenceHeight = (int)ch;
                        }
                        CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
                    }

                    // Intrinsics are in camera-image pixels; the depth map covers the same view.
                    matrix_float3x3 k = _frame.camera.intrinsics;
                    CGSize imageRes = _frame.camera.imageResolution;
                    if (imageRes.width > 0 && imageRes.height > 0) {
                        float sx = (float)width / (float)imageRes.width;
                        float sy = (float)height / (float)imageRes.height;
                        out->fx = k.columns[0][0] * sx;
                        out->fy = k.columns[1][1] * sy;
                        out->cx = k.columns[2][0] * sx;
                        out->cy = k.columns[2][1] * sy;
                    }
                    out->cameraToWorld = VROConvert::toMatrix4f(_frame.camera.transform);
                    return true;
                }
            }
        }
    }

    // Monocular estimate: the estimator's own buffers, with the pose of the frame it was
    // inferred from. Its image is a crop of the camera image, so intrinsics stay unknown.
    if (session) {
        auto estimator = session->getMonocularDepthEstimator();
        if (estimator && estimator->isAvailable()) {
            int w = 0, h = 0;
            VROMatrix4f cameraToWorld;
            if (estimator->snapshotDepthBuffers(out->depth, out->confidence, w, h, &cameraToWorld)) {
                out->width = w;
                out->height = h;
                if (out->confidence.size() == out->depth.size()) {
                    out->confidenceWidth = w;
                    out->confidenceHeight = h;
                } else {
                    out->confidence.clear();
                }
                out->source = "monocular";
                out->fx = out->fy = out->cx = out->cy = 0;
                out->cameraToWorld = cameraToWorld;
                return true;
            }
        }
    }
    return false;
}

VROMatrix4f VROARFrameiOS::getDepthTextureTransform() const {
    /*
     ARKit's displayTransformForOrientation maps FROM camera image (normalized) TO screen.
     We need the inverse: FROM screen UV TO depth texture UV.

     For LiDAR: depth map matches camera image space, so the ARKit inverse is sufficient.
     For monocular: depth texture is 518x518 (ScaleFill crop of camera image), so we
     need to compose the ARKit inverse with a crop correction.
     */
    UIInterfaceOrientation orientation = VROConvert::toDeviceOrientation(_orientation);
    CGSize viewportSize = CGSizeMake(_viewport.getWidth()  / _viewport.getContentScaleFactor(),
                                     _viewport.getHeight() / _viewport.getContentScaleFactor());

    CGAffineTransform arkitInverse = CGAffineTransformInvert(
        [_frame displayTransformForOrientation:orientation viewportSize:viewportSize]);

    // Check if monocular depth is active
    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    bool isMonocular = session && session->isPreferMonocularDepth();
    if (!isMonocular) {
        // Also check: no LiDAR but monocular available
        if (@available(iOS 14.0, *)) {
            isMonocular = (_frame.sceneDepth == nil) && session &&
                          session->getMonocularDepthEstimator() != nullptr;
        }
    }

    CGAffineTransform finalTransform = arkitInverse;

    if (isMonocular) {
        /*
         Monocular depth texture transform: screenUV → depth texture UV.

         Chain: screenUV → arkitInverse → landscape camera UV
                         → Step 2 rotation (orientation-dependent) → model input UV
                         → Step 3 ScaleFill crop → depth texture UV

         Step 1: arkitInverse gives landscape camera UV (pixel buffer is always landscape in ARKit).
         Step 2: Rotate to match the orientation tag passed to Vision (getImageOrientation()).
                 The depth output is in the same space as the model input.
         Step 3: ScaleFill center-crop: model crops modelW×modelH to depthW×depthH.
         */

        float ai_a = arkitInverse.a, ai_b = arkitInverse.b;
        float ai_c = arkitInverse.c, ai_d = arkitInverse.d;
        float ai_tx = arkitInverse.tx, ai_ty = arkitInverse.ty;

        int depthW = 518, depthH = 518;
        if (session) {
            auto est = session->getMonocularDepthEstimator();
            if (est) {
                depthW = est->getDepthBufferWidth();
                depthH = est->getDepthBufferHeight();
                if (depthW <= 0 || depthH <= 0) { depthW = 518; depthH = 518; }
            }
        }

        CGSize imageRes = _frame.camera.imageResolution;
        float imgW = imageRes.width;   // landscape pixel-buffer width  (e.g. 3840)
        float imgH = imageRes.height;  // landscape pixel-buffer height (e.g. 2160)

        // Pre-crop UV coefficients:  pre_u = a_sx*sx + a_sy*sy + a_c
        //                            pre_v = b_sx*sx + b_sy*sy + b_c
        float a_sx, a_sy, a_c;
        float b_sx, b_sy, b_c;
        float modelW, modelH;

        switch (_orientation) {
            case VROCameraOrientation::Portrait:
                // Vision tag: Right (90°CW) → pre_u = 1-lv, pre_v = lu
                a_sx = -ai_b;  a_sy = -ai_d;  a_c = 1.0f - ai_ty;
                b_sx =  ai_a;  b_sy =  ai_c;  b_c = ai_tx;
                modelW = imgH; modelH = imgW;
                break;
            case VROCameraOrientation::PortraitUpsideDown:
                // Vision tag: Left (90°CCW) → pre_u = lv, pre_v = 1-lu
                a_sx =  ai_b;  a_sy =  ai_d;  a_c = ai_ty;
                b_sx = -ai_a;  b_sy = -ai_c;  b_c = 1.0f - ai_tx;
                modelW = imgH; modelH = imgW;
                break;
            case VROCameraOrientation::LandscapeRight:
                // Vision tag: Up (identity) → pre_u = lu, pre_v = lv
                a_sx =  ai_a;  a_sy =  ai_c;  a_c = ai_tx;
                b_sx =  ai_b;  b_sy =  ai_d;  b_c = ai_ty;
                modelW = imgW; modelH = imgH;
                break;
            case VROCameraOrientation::LandscapeLeft:
                // Vision tag: Down (180°) → pre_u = 1-lu, pre_v = 1-lv
                a_sx = -ai_a;  a_sy = -ai_c;  a_c = 1.0f - ai_tx;
                b_sx = -ai_b;  b_sy = -ai_d;  b_c = 1.0f - ai_ty;
                modelW = imgW; modelH = imgH;
                break;
            default:
                a_sx = -ai_b;  a_sy = -ai_d;  a_c = 1.0f - ai_ty;
                b_sx =  ai_a;  b_sy =  ai_c;  b_c = ai_tx;
                modelW = imgH; modelH = imgW;
                break;
        }

        // ScaleFill: model center-crops modelW×modelH image to depthW×depthH square
        float scale = std::max((float)depthW / modelW, (float)depthH / modelH);
        float scaledW = modelW * scale;
        float scaledH = modelH * scale;
        float cropU = (scaledW - depthW) / (2.0f * scaledW);
        float cropV = (scaledH - depthH) / (2.0f * scaledH);
        float visU = 1.0f - 2.0f * cropU;
        float visV = 1.0f - 2.0f * cropV;

        float du_sx = a_sx / visU;
        float du_sy = a_sy / visU;
        float du_c  = (a_c - cropU) / visU;
        float dv_sx = b_sx / visV;
        float dv_sy = b_sy / visV;
        float dv_c  = (b_c - cropV) / visV;

        VROMatrix4f matrix;
        matrix[0]  = du_sx;
        matrix[1]  = dv_sx;
        matrix[4]  = du_sy;
        matrix[5]  = dv_sy;
        matrix[12] = du_c;
        matrix[13] = dv_c;
        return matrix;
    }

    VROMatrix4f matrix;
    matrix[0] = finalTransform.a;
    matrix[1] = finalTransform.b;
    matrix[4] = finalTransform.c;
    matrix[5] = finalTransform.d;
    matrix[12] = finalTransform.tx;
    matrix[13] = finalTransform.ty;
    return matrix;
}

VROMatrix4f VROARFrameiOS::getDepthDebugTextureTransform() const {
    UIInterfaceOrientation orientation = VROConvert::toDeviceOrientation(_orientation);
    CGSize viewportSize = CGSizeMake(_viewport.getWidth()  / _viewport.getContentScaleFactor(),
                                     _viewport.getHeight() / _viewport.getContentScaleFactor());

    CGAffineTransform arkitInverse = CGAffineTransformInvert(
        [_frame displayTransformForOrientation:orientation viewportSize:viewportSize]);

    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    bool isMonocular = session && session->isPreferMonocularDepth();
    if (!isMonocular) {
        if (@available(iOS 14.0, *)) {
            isMonocular = (_frame.sceneDepth == nil) && session &&
                          session->getMonocularDepthEstimator() != nullptr;
        }
    }

    float ai_a = arkitInverse.a, ai_b = arkitInverse.b;
    float ai_c = arkitInverse.c, ai_d = arkitInverse.d;
    float ai_tx = arkitInverse.tx, ai_ty = arkitInverse.ty;

    if (isMonocular) {
        // Orientation rotation only — no ScaleFill crop correction.
        // This maps the full screen [0,1]×[0,1] to the full depth texture
        // [0,1]×[0,1], giving a single full-screen debug overlay without
        // magenta "no-data" bands at the coverage edges.
        float a_sx, a_sy, a_c;
        float b_sx, b_sy, b_c;

        switch (_orientation) {
            case VROCameraOrientation::Portrait:
                a_sx = -ai_b;  a_sy = -ai_d;  a_c = 1.0f - ai_ty;
                b_sx =  ai_a;  b_sy =  ai_c;  b_c = ai_tx;
                break;
            case VROCameraOrientation::PortraitUpsideDown:
                a_sx =  ai_b;  a_sy =  ai_d;  a_c = ai_ty;
                b_sx = -ai_a;  b_sy = -ai_c;  b_c = 1.0f - ai_tx;
                break;
            case VROCameraOrientation::LandscapeRight:
                a_sx =  ai_a;  a_sy =  ai_c;  a_c = ai_tx;
                b_sx =  ai_b;  b_sy =  ai_d;  b_c = ai_ty;
                break;
            case VROCameraOrientation::LandscapeLeft:
                a_sx = -ai_a;  a_sy = -ai_c;  a_c = 1.0f - ai_tx;
                b_sx = -ai_b;  b_sy = -ai_d;  b_c = 1.0f - ai_ty;
                break;
            default:
                a_sx = -ai_b;  a_sy = -ai_d;  a_c = 1.0f - ai_ty;
                b_sx =  ai_a;  b_sy =  ai_c;  b_c = ai_tx;
                break;
        }

        VROMatrix4f matrix;
        matrix[0]  = a_sx;
        matrix[1]  = b_sx;
        matrix[4]  = a_sy;
        matrix[5]  = b_sy;
        matrix[12] = a_c;
        matrix[13] = b_c;
        return matrix;
    }

    // Non-monocular (LiDAR): same as the full transform (no crop correction needed).
    VROMatrix4f matrix;
    matrix[0] = ai_a;
    matrix[1] = ai_b;
    matrix[4] = ai_c;
    matrix[5] = ai_d;
    matrix[12] = ai_tx;
    matrix[13] = ai_ty;
    return matrix;
}

float VROARFrameiOS::getSemanticLabelFraction(VROSemanticLabel label) {
    // Scene Semantics on iOS is provided through the ARCore SDK
    // Delegate to the session which has access to the ARCore provider
    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    if (session) {
        return session->getSemanticLabelFraction(label);
    }
    return 0.0f;
}

#pragma mark - Depth Mesh Generation

std::shared_ptr<VROARDepthMesh> VROARFrameiOS::generateDepthMesh(
    int stride,
    float minConfidence,
    float maxDepth)
{
    if (@available(iOS 14.0, *)) {
        // Prefer smoothed depth if available (temporal smoothing reduces noise)
        ARDepthData *depthData = _frame.smoothedSceneDepth;
        if (!depthData) {
            depthData = _frame.sceneDepth;
        }
        if (!depthData) {
            // W5: Fallback to monocular depth on non-LiDAR devices
            std::shared_ptr<VROARSessioniOS> monoSession = _session.lock();
            auto est = monoSession ? monoSession->getMonocularDepthEstimator() : nullptr;
            if (!est || !est->isAvailable()) {
                return nullptr;
            }

            std::vector<float> monoDepth, monoConf;
            int depthW = 0, depthH = 0;
            // The pose the depth was inferred at, not this frame's: inference lags the camera,
            // and the world mesh fuses whatever pose the surface is placed with.
            VROMatrix4f monoCameraToWorld;
            if (!est->snapshotDepthBuffers(monoDepth, monoConf, depthW, depthH, &monoCameraToWorld)) {
                return nullptr;
            }

            matrix_float3x3 intrinsics = _frame.camera.intrinsics;
            float fx = intrinsics.columns[0][0];
            float fy = intrinsics.columns[1][1];
            float cx = intrinsics.columns[2][0];
            float cy = intrinsics.columns[2][1];
            CGSize imageRes = _frame.camera.imageResolution;
            float imgW = imageRes.width;
            float imgH = imageRes.height;

            // ScaleFill crop parameters (mirrors getDepthTextureTransform logic)
            float modelW = (_orientation == VROCameraOrientation::Portrait ||
                            _orientation == VROCameraOrientation::PortraitUpsideDown)
                           ? imgH : imgW;
            float modelH = (modelW == imgH) ? imgW : imgH;
            float scl = std::max((float)depthW / modelW, (float)depthH / modelH);
            float cropU = (modelW * scl - depthW) / (2.0f * modelW * scl);
            float cropV = (modelH * scl - depthH) / (2.0f * modelH * scl);
            float visU = 1.0f - 2.0f * cropU;
            float visV = 1.0f - 2.0f * cropV;

            VROMatrix4f cameraToWorld = monoCameraToWorld;
            int gridW = (depthW + stride - 1) / stride;
            int gridH = (depthH + stride - 1) / stride;

            std::vector<VROVector3f> vertices;
            std::vector<float>      confidences;
            std::vector<int>        indices;
            std::vector<float>      depths;
            std::vector<int>        vmap(gridW * gridH, -1);
            vertices.reserve(gridW * gridH);
            confidences.reserve(gridW * gridH);
            depths.reserve(gridW * gridH);
            indices.reserve(gridW * gridH * 6);

            int vi = 0;
            for (int gy = 0; gy < gridH; gy++) {
                for (int gx = 0; gx < gridW; gx++) {
                    int px = gx * stride, py = gy * stride;
                    if (px >= depthW || py >= depthH) continue;

                    float d = monoDepth[py * depthW + px];
                    if (d <= 0 || d > maxDepth || std::isnan(d) || std::isinf(d)) continue;

                    float conf = monoConf.empty() ? 0.5f : monoConf[py * depthW + px];
                    if (conf < minConfidence) continue;

                    // Inverse map: depth pixel → camera image pixel
                    float du = (float)px / std::max(depthW - 1, 1);
                    float dv = (float)py / std::max(depthH - 1, 1);
                    float pre_u = du * visU + cropU;
                    float pre_v = dv * visV + cropV;

                    float lu, lv;
                    switch (_orientation) {
                        case VROCameraOrientation::Portrait:
                            lu = pre_v; lv = 1.0f - pre_u; break;
                        case VROCameraOrientation::PortraitUpsideDown:
                            lu = 1.0f - pre_v; lv = pre_u; break;
                        case VROCameraOrientation::LandscapeLeft:
                            lu = 1.0f - pre_u; lv = 1.0f - pre_v; break;
                        default: // LandscapeRight: identity
                            lu = pre_u; lv = pre_v; break;
                    }

                    float img_x = lu * imgW;
                    float img_y = lv * imgH;
                    float camX = (img_x - cx) * d / fx;
                    float camY = (img_y - cy) * d / fy;
                    VROVector4f worldPos = cameraToWorld.multiply(VROVector4f(camX, -camY, -d, 1.0f));

                    vmap[gy * gridW + gx] = vi++;
                    vertices.push_back(VROVector3f(worldPos.x, worldPos.y, worldPos.z));
                    confidences.push_back(conf);
                    depths.push_back(d);
                }
            }

            const float maxDiff = 0.3f;
            for (int gy = 0; gy < gridH - 1; gy++) {
                for (int gx = 0; gx < gridW - 1; gx++) {
                    int i00 = vmap[gy * gridW + gx],       i10 = vmap[gy * gridW + (gx+1)];
                    int i01 = vmap[(gy+1) * gridW + gx],   i11 = vmap[(gy+1) * gridW + (gx+1)];
                    if (i00 < 0 || i10 < 0 || i01 < 0 || i11 < 0) continue;
                    float dmax = std::max({std::abs(depths[i00]-depths[i10]),
                                           std::abs(depths[i00]-depths[i01]),
                                           std::abs(depths[i10]-depths[i11]),
                                           std::abs(depths[i01]-depths[i11])});
                    if (dmax < maxDiff) {
                        indices.push_back(i00); indices.push_back(i10); indices.push_back(i01);
                        indices.push_back(i10); indices.push_back(i11); indices.push_back(i01);
                    }
                }
            }

            if (vertices.empty() || indices.empty()) return nullptr;
            return std::make_shared<VROARDepthMesh>(
                std::move(vertices), std::move(indices), std::move(confidences), "monocular");
        }

        CVPixelBufferRef depthMap = depthData.depthMap;
        CVPixelBufferRef confidenceMap = depthData.confidenceMap;

        if (!depthMap) {
            pinfo("VROARFrameiOS: Depth map is null");
            return nullptr;
        }

        CVPixelBufferLockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
        if (confidenceMap) {
            CVPixelBufferLockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
        }

        int depthWidth = (int)CVPixelBufferGetWidth(depthMap);
        int depthHeight = (int)CVPixelBufferGetHeight(depthMap);

        pinfo("VROARFrameiOS: Depth map size: %dx%d", depthWidth, depthHeight);

        if (depthWidth <= 0 || depthHeight <= 0) {
            CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
            if (confidenceMap) {
                CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
            }
            return nullptr;
        }

        float *depthValues = (float *)CVPixelBufferGetBaseAddress(depthMap);
        uint8_t *confidenceValues = confidenceMap ?
            (uint8_t *)CVPixelBufferGetBaseAddress(confidenceMap) : nullptr;

        // Get camera intrinsics for proper unprojection
        // ARKit intrinsics are:
        //   fx  0  cx
        //   0  fy  cy
        //   0   0   1
        // where (fx, fy) are focal lengths in pixels and (cx, cy) is principal point
        matrix_float3x3 intrinsics = _frame.camera.intrinsics;
        float fx = intrinsics.columns[0][0];
        float fy = intrinsics.columns[1][1];
        float cx = intrinsics.columns[2][0];
        float cy = intrinsics.columns[2][1];

        // Get camera image resolution (intrinsics are relative to this)
        CGSize imageRes = _frame.camera.imageResolution;
        float imageWidth = imageRes.width;
        float imageHeight = imageRes.height;

        // Scale intrinsics to depth map resolution
        float scaleX = (float)depthWidth / imageWidth;
        float scaleY = (float)depthHeight / imageHeight;
        fx *= scaleX;
        fy *= scaleY;
        cx *= scaleX;
        cy *= scaleY;

        pinfo("VROARFrameiOS: Scaled intrinsics fx=%.2f fy=%.2f cx=%.2f cy=%.2f", fx, fy, cx, cy);

        // Get camera transform (camera-to-world)
        VROMatrix4f cameraToWorld = VROConvert::toMatrix4f(_frame.camera.transform);

        // Calculate grid dimensions based on stride
        int gridWidth = (depthWidth + stride - 1) / stride;
        int gridHeight = (depthHeight + stride - 1) / stride;

        // Prepare output buffers
        std::vector<VROVector3f> vertices;
        std::vector<float> confidences;
        std::vector<int> indices;
        std::vector<float> depthsAtVertices; // Store original depths for discontinuity check

        vertices.reserve(gridWidth * gridHeight);
        confidences.reserve(gridWidth * gridHeight);
        depthsAtVertices.reserve(gridWidth * gridHeight);
        indices.reserve(gridWidth * gridHeight * 6);

        // Map from grid position to vertex index (-1 if invalid)
        std::vector<int> vertexMap(gridWidth * gridHeight, -1);

        int skippedInvalid = 0;
        int skippedConfidence = 0;

        // Generate vertices by sampling depth at stride intervals
        int vertexIndex = 0;
        for (int gy = 0; gy < gridHeight; gy++) {
            for (int gx = 0; gx < gridWidth; gx++) {
                int px = gx * stride;
                int py = gy * stride;

                if (px >= depthWidth || py >= depthHeight) continue;

                int pixelIndex = py * depthWidth + px;
                float depthMeters = depthValues[pixelIndex];

                // Skip invalid depth
                if (depthMeters <= 0 || depthMeters > maxDepth || std::isnan(depthMeters) || std::isinf(depthMeters)) {
                    skippedInvalid++;
                    continue;
                }

                // Check confidence if available
                // ARKit confidence: 0=low, 1=medium, 2=high
                float confidence = 1.0f;
                if (confidenceValues) {
                    uint8_t confLevel = confidenceValues[pixelIndex];
                    confidence = confLevel / 2.0f;  // Normalize to 0-1
                }
                if (confidence < minConfidence) {
                    skippedConfidence++;
                    continue;
                }

                // Unproject from depth image coordinates to camera space using intrinsics
                // In depth image: (0,0) is top-left, Y increases downward
                // camX: positive to the right of principal point
                // camY: positive below the principal point (depth image convention)
                // camZ: depth in meters (positive into the scene)
                float camX = (px - cx) * depthMeters / fx;
                float camY = (py - cy) * depthMeters / fy;
                float camZ = depthMeters;

                // Convert to ARKit camera space:
                // ARKit: X-right, Y-up, Z-backward (camera looks along -Z)
                // - X stays the same (right is positive in both)
                // - Y is negated (depth image has Y-down, ARKit has Y-up)
                // - Z is negated (depth is forward-positive, ARKit has Z-backward)
                VROVector4f camPos(camX, -camY, -camZ, 1.0f);

                // Transform to world space
                VROVector4f worldPos = cameraToWorld.multiply(camPos);

                vertexMap[gy * gridWidth + gx] = vertexIndex++;
                vertices.push_back(VROVector3f(worldPos.x, worldPos.y, worldPos.z));
                confidences.push_back(confidence);
                depthsAtVertices.push_back(depthMeters);
            }
        }

        pinfo("VROARFrameiOS: Generated %d vertices (skipped %d invalid, %d low confidence)",
              (int)vertices.size(), skippedInvalid, skippedConfidence);

        // Debug: Print bounding box of vertices
        if (!vertices.empty()) {
            VROVector3f minPt = vertices[0];
            VROVector3f maxPt = vertices[0];
            for (const auto& v : vertices) {
                minPt.x = std::min(minPt.x, v.x);
                minPt.y = std::min(minPt.y, v.y);
                minPt.z = std::min(minPt.z, v.z);
                maxPt.x = std::max(maxPt.x, v.x);
                maxPt.y = std::max(maxPt.y, v.y);
                maxPt.z = std::max(maxPt.z, v.z);
            }
            pinfo("VROARFrameiOS: Mesh bounds min=(%.2f, %.2f, %.2f) max=(%.2f, %.2f, %.2f)",
                  minPt.x, minPt.y, minPt.z, maxPt.x, maxPt.y, maxPt.z);
        }

        // Generate triangle indices, skipping triangles that span depth discontinuities
        const float maxDepthDiff = 0.3f; // 30cm threshold
        int skippedDiscontinuity = 0;
        int triangleCount = 0;

        for (int gy = 0; gy < gridHeight - 1; gy++) {
            for (int gx = 0; gx < gridWidth - 1; gx++) {
                int i00 = vertexMap[gy * gridWidth + gx];
                int i10 = vertexMap[gy * gridWidth + (gx + 1)];
                int i01 = vertexMap[(gy + 1) * gridWidth + gx];
                int i11 = vertexMap[(gy + 1) * gridWidth + (gx + 1)];

                // All four corners must have valid vertices
                if (i00 >= 0 && i10 >= 0 && i01 >= 0 && i11 >= 0) {
                    // Check for depth discontinuities using original depth values
                    float d00 = depthsAtVertices[i00];
                    float d10 = depthsAtVertices[i10];
                    float d01 = depthsAtVertices[i01];
                    float d11 = depthsAtVertices[i11];

                    float diff1 = std::abs(d00 - d10);
                    float diff2 = std::abs(d00 - d01);
                    float diff3 = std::abs(d10 - d11);
                    float diff4 = std::abs(d01 - d11);
                    float maxDiffVal = std::max(std::max(diff1, diff2), std::max(diff3, diff4));

                    if (maxDiffVal < maxDepthDiff) {
                        // Triangle 1
                        indices.push_back(i00);
                        indices.push_back(i10);
                        indices.push_back(i01);

                        // Triangle 2
                        indices.push_back(i10);
                        indices.push_back(i11);
                        indices.push_back(i01);

                        triangleCount += 2;
                    } else {
                        skippedDiscontinuity++;
                    }
                }
            }
        }

        pinfo("VROARFrameiOS: Generated %d triangles (skipped %d quads due to discontinuity)",
              triangleCount, skippedDiscontinuity);

        CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
        if (confidenceMap) {
            CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
        }

        if (vertices.empty() || indices.empty()) {
            pinfo("VROARFrameiOS: No valid mesh generated (vertices=%d, indices=%d)",
                  (int)vertices.size(), (int)indices.size());
            return nullptr;
        }

        return std::make_shared<VROARDepthMesh>(
            std::move(vertices),
            std::move(indices),
            std::move(confidences),
            "lidar"
        );
    }

    return nullptr;
}

std::shared_ptr<VROARDepthMesh> VROARFrameiOS::generateMeshAnchorMesh() {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 130400
    if (@available(iOS 13.4, *)) {
        std::vector<VROVector3f> allVertices;
        std::vector<int> allIndices;

        for (ARAnchor *anchor in _frame.anchors) {
            if (![anchor isKindOfClass:[ARMeshAnchor class]]) {
                continue;
            }
            ARMeshAnchor *meshAnchor = (ARMeshAnchor *)anchor;
            ARMeshGeometry *geometry = meshAnchor.geometry;
            if (!geometry) continue;

            VROMatrix4f transform = VROConvert::toMatrix4f(meshAnchor.transform);
            int baseIndex = (int)allVertices.size();

            // Vertices are stored in a MTLBuffer in the anchor's local coordinate space
            ARGeometrySource *vs = geometry.vertices;
            const uint8_t *vbuf = (const uint8_t *)[vs.buffer contents] + vs.offset;
            for (NSUInteger i = 0; i < vs.count; i++) {
                const float *p = (const float *)(vbuf + i * vs.stride);
                VROVector3f worldPos = transform.multiply(VROVector3f(p[0], p[1], p[2]));
                allVertices.push_back(worldPos);
            }

            // Face indices from MTLBuffer (uint32 per ARKit docs)
            ARGeometryElement *fe = geometry.faces;
            const uint8_t *fbuf = (const uint8_t *)[fe.buffer contents];
            NSUInteger triCount = fe.count;
            NSUInteger bpi = fe.bytesPerIndex;
            for (NSUInteger t = 0; t < triCount; t++) {
                for (int v = 0; v < 3; v++) {
                    NSUInteger off = (t * 3 + v) * bpi;
                    int idx = (bpi == 4) ? (int)(*(const uint32_t *)(fbuf + off))
                                        : (int)(*(const uint16_t *)(fbuf + off));
                    allIndices.push_back(baseIndex + idx);
                }
            }
        }

        if (allVertices.empty() || allIndices.empty()) {
            return nullptr;
        }

        return std::make_shared<VROARDepthMesh>(
            std::move(allVertices),
            std::move(allIndices),
            std::vector<float>(),
            "lidar"
        );
    }
#endif
    return nullptr;
}

std::shared_ptr<VROARDepthMesh> VROARFrameiOS::generatePlaneMesh() {
    std::vector<VROVector3f> allVertices;
    std::vector<int> allIndices;

    for (ARAnchor *anchor in _frame.anchors) {
        if (![anchor isKindOfClass:[ARPlaneAnchor class]]) {
            continue;
        }
        ARPlaneAnchor *planeAnchor = (ARPlaneAnchor *)anchor;
        VROMatrix4f transform = VROConvert::toMatrix4f(planeAnchor.transform);
        int baseIndex = (int)allVertices.size();

#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
        if (@available(iOS 11.3, *)) {
            ARPlaneGeometry *geometry = planeAnchor.geometry;
            if (geometry && geometry.vertexCount > 0 && geometry.triangleCount > 0) {
                for (NSUInteger i = 0; i < geometry.vertexCount; i++) {
                    vector_float3 v = geometry.vertices[i];
                    allVertices.push_back(transform.multiply(VROVector3f(v.x, v.y, v.z)));
                }
                const int16_t *tri = geometry.triangleIndices;
                for (NSUInteger t = 0; t < geometry.triangleCount; t++) {
                    allIndices.push_back(baseIndex + (int)tri[t * 3 + 0]);
                    allIndices.push_back(baseIndex + (int)tri[t * 3 + 1]);
                    allIndices.push_back(baseIndex + (int)tri[t * 3 + 2]);
                }
                continue;
            }
        }
#endif
        // Fallback: fan-triangulate the boundary polygon
        if (planeAnchor.geometry && planeAnchor.geometry.boundaryVertexCount >= 3) {
            ARPlaneGeometry *geometry = planeAnchor.geometry;
            NSUInteger bCount = geometry.boundaryVertexCount;
            for (NSUInteger i = 0; i < bCount; i++) {
                vector_float3 v = geometry.boundaryVertices[i];
                allVertices.push_back(transform.multiply(VROVector3f(v.x, v.y, v.z)));
            }
            for (NSUInteger i = 1; i + 1 < bCount; i++) {
                allIndices.push_back(baseIndex);
                allIndices.push_back(baseIndex + (int)i);
                allIndices.push_back(baseIndex + (int)i + 1);
            }
        }
    }

    if (allVertices.empty() || allIndices.empty()) {
        return nullptr;
    }

    return std::make_shared<VROARDepthMesh>(
        std::move(allVertices),
        std::move(allIndices),
        std::vector<float>(),
        "plane"
    );
}

float VROARFrameiOS::sampleDepthTextureAtUV(std::shared_ptr<VROTexture> texture, float u, float v) const {
    if (!texture) {
        return 0.0f;
    }

    // Clamp UV coordinates to valid range
    u = std::max(0.0f, std::min(1.0f, u));
    v = std::max(0.0f, std::min(1.0f, v));

    // For iOS depth textures, we need to access the underlying CVPixelBuffer
    // Check if this is a LiDAR depth texture
    if (@available(iOS 14.0, *)) {
        if (_frame.sceneDepth && _frame.sceneDepth.depthMap) {
            CVPixelBufferRef depthMap = _frame.sceneDepth.depthMap;
            CVPixelBufferLockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);

            size_t width = CVPixelBufferGetWidth(depthMap);
            size_t height = CVPixelBufferGetHeight(depthMap);
            Float32 *depthData = (Float32 *)CVPixelBufferGetBaseAddress(depthMap);

            if (depthData) {
                // Convert UV to pixel coordinates
                int x = static_cast<int>(u * (width - 1));
                int y = static_cast<int>(v * (height - 1));

                // Clamp to valid pixel range
                x = std::max(0, std::min(static_cast<int>(width - 1), x));
                y = std::max(0, std::min(static_cast<int>(height - 1), y));

                float depth = depthData[y * width + x];

                CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
                return depth;
            }

            CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
        }
    }

    // Fallback: Try to sample from monocular depth texture
    std::shared_ptr<VROARSessioniOS> session = _session.lock();
    if (session) {
        auto depthEstimator = session->getMonocularDepthEstimator();
        if (depthEstimator && depthEstimator->isAvailable()) {
            std::shared_ptr<VROTexture> monoDepth = depthEstimator->getDepthTexture();
            if (monoDepth && monoDepth == texture) {
                // Access CPU-side depth buffer
                const float* depthData = depthEstimator->getDepthBufferData();
                int width = depthEstimator->getDepthBufferWidth();
                int height = depthEstimator->getDepthBufferHeight();

                if (depthData && width > 0 && height > 0) {
                    // Convert UV to pixel coordinates
                    int x = static_cast<int>(u * (width - 1));
                    int y = static_cast<int>(v * (height - 1));

                    // Clamp to valid pixel range
                    x = std::max(0, std::min(width - 1, x));
                    y = std::max(0, std::min(height - 1, y));

                    // Sample depth buffer (row-major storage)
                    return depthData[y * width + x];
                }
            }
        }
    }

    return 0.0f;
}

float VROARFrameiOS::sampleConfidenceAtUV(float u, float v) const {
    // Clamp UV coordinates to valid range
    u = std::max(0.0f, std::min(1.0f, u));
    v = std::max(0.0f, std::min(1.0f, v));

    if (@available(iOS 14.0, *)) {
        ARDepthData *sceneDepth = _frame.sceneDepth;
        if (sceneDepth != nil && sceneDepth.confidenceMap != nil) {
            CVPixelBufferRef confidenceMap = sceneDepth.confidenceMap;
            CVPixelBufferLockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);

            size_t width  = CVPixelBufferGetWidth(confidenceMap);
            size_t height = CVPixelBufferGetHeight(confidenceMap);
            size_t stride = CVPixelBufferGetBytesPerRow(confidenceMap);   // may be padded
            const uint8_t *data = (const uint8_t *)CVPixelBufferGetBaseAddress(confidenceMap);

            if (data && width > 0 && height > 0) {
                int x = std::max(0, std::min(static_cast<int>(width  - 1),
                                             static_cast<int>(u * (width  - 1))));
                int y = std::max(0, std::min(static_cast<int>(height - 1),
                                             static_cast<int>(v * (height - 1))));

                // ARConfidenceLevel: Low=0, Medium=1, High=2
                uint8_t level = data[y * stride + x];
                CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);

                // Normalize to [0,1]: low=0.0, medium=0.5, high=1.0
                return static_cast<float>(level) / static_cast<float>(ARConfidenceLevelHigh);
            }

            CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
        }
    }

    // Confidence unavailable (no LiDAR / no confidence map) → "unknown".
    return -1.0f;
}

#endif
