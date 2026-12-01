//
//  VROImageTrackerORB.h
//  ViroRenderer
//
//  Finds a planar image target in a grayscale camera frame and solves its pose,
//  for platforms whose AR runtime has no image tracking (Quest, through the
//  passthrough camera). Self-contained: FAST corners on an image pyramid, ORB
//  descriptors (oriented BRIEF), brute-force Hamming matching with a ratio test,
//  a RANSAC homography, and the pose decomposed from the homography with the
//  camera intrinsics and the target's physical width.
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.
//

#ifndef VROImageTrackerORB_h
#define VROImageTrackerORB_h

#include <array>
#include <cstdint>
#include <vector>

struct VROGrayImage {
    const uint8_t *data = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;   // bytes per row
};

struct VROORBFeature {
    float x = 0, y = 0;          // level-0 pixels
    float angle = 0;             // radians
    int level = 0;
    std::array<uint32_t, 8> desc{}; // 256 bits
};

struct VROImageTrackerResult {
    bool found = false;
    int inliers = 0;
    /** Target corners in frame pixels: top-left, top-right, bottom-right, bottom-left. */
    std::array<float, 8> corners{};
    /**
     Target pose in the camera's optical frame (+X right, +Y down, +Z forward), metres:
     a point (u, v, 0) on the target, u along its width from its centre, v down its
     height, maps to R * (u, v, 0) + t. R is row-major.
     */
    std::array<float, 9> rotation{};
    std::array<float, 3> translation{};
};

class VROImageTrackerORB {
public:
    /**
     The target: its image and its physical width in metres. maxFeatures bounds the
     features kept per image.
     */
    VROImageTrackerORB(const VROGrayImage &target, float physicalWidth, int maxFeatures = 1000);

    /** Whether the target image had enough texture to be tracked at all. */
    bool isTrackable() const { return _targetFeatures.size() >= kMinInliers; }

    /** Looks for the target in a frame taken by a camera with these pinhole intrinsics (frame pixels). */
    VROImageTrackerResult find(const VROGrayImage &frame, float fx, float fy, float cx, float cy) const;

    // Exposed for tests.
    static std::vector<VROORBFeature> detect(const VROGrayImage &image, int maxFeatures);
    static bool findHomography(const std::vector<std::array<float, 2>> &src,
                               const std::vector<std::array<float, 2>> &dst,
                               std::array<double, 9> &H, std::vector<bool> &inlierMask);

    static const size_t kMinInliers = 15;

private:
    std::vector<VROORBFeature> _targetFeatures;
    int _targetWidth = 0, _targetHeight = 0;
    float _physicalWidth = 0;
    int _maxFeatures = 1000;
};

#endif /* VROImageTrackerORB_h */
