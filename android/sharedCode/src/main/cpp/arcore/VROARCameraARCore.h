//
//  VROARCameraARCore.h
//  ViroKit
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

#ifndef VROARCameraARCore_h
#define VROARCameraARCore_h

#include "VROARCamera.h"
#include "ARCore_API.h"
#include "VROVector3f.h"
#include "VROMatrix4f.h"
#include "VROARSessionARCore.h"
#include <functional>
#include <memory>

class VROARSessionARCore;
class VROARFrameARCore;
enum class VROCameraOrientation;

class VROARCameraARCore : public VROARCamera {
public:
    
    VROARCameraARCore(arcore::Frame *frame,
                      std::shared_ptr<VROARSessionARCore> session);
    virtual ~VROARCameraARCore();
    
    VROARTrackingState getTrackingState() const;
    VROARTrackingStateReason getLimitedTrackingStateReason() const;
    
    VROMatrix4f getRotation() const;
    VROVector3f getPosition() const;

    /*
     Pose of the camera that took the CPU image, axes aligned with that image.
     getRotation() is the display-oriented pose ARCore renders with, which on a
     portrait phone is this rolled 90 degrees about the optical axis; anything
     doing geometry on the landscape image wants this one.
     */
    VROMatrix4f getImageRotation() const;
    VROVector3f getImagePosition() const;
    /* getImageRotation() and getImagePosition() as one transform. */
    VROMatrix4f getImageTransform() const override;

    VROMatrix4f getProjection(VROViewport viewport, float near, float far, VROFieldOfView *outFOV);

    /*
     Get the image data in RGBA8888 format. The passed in data buffer must be large enough to
     fit the data (image width * image height * 4 bytes). These functions are only valid if
     isImageDataAvailable returns true.

     Note these functions return the 'cropped' image data, which matches the dimensions and
     rotation of the current AR viewport.
     */
    bool isImageDataAvailable();
    void getImageData(uint8_t *outImageData);
    VROVector3f getImageSize();
    bool getImageIntrinsics(float *outFx, float *outFy, float *outCx, float *outCy) override;
    VROVector3f getIntrinsicsImageSize() override;

    /*
     Retrieve the rotated camera image data in RGBA, rotated to display orientation but NOT cropped
     to the viewport (i.e. the full field of view). Use getRotatedImageSize() to size the buffer.
     This is what on-device ML (e.g. the object detector) should consume: cropping to the viewport
     first throws away most of the frame and breaks detection coverage.
     */
    void getRotatedImageData(uint8_t *outImageData);
    VROVector3f getRotatedImageSize();

    /*
     Viewport crop rectangle, in rotated-image (getRotatedImageSize) pixel space: the region of the
     rotated image that the AR background actually shows on screen. Consumers map detections from
     the full rotated image onto the view with this (the Android analog of iOS displayTransform).
     */
    void getViewportCropRectangle(int *outLeft, int *outTop, int *outWidth, int *outHeight);
    // The same, for a camera image of the given (unrotated) size, without loading the image.
    void getViewportCropRectangle(int imageWidth, int imageHeight,
                                  int *outLeft, int *outTop, int *outWidth, int *outHeight);

    /*
     Calls fn with this frame's camera image: the one this camera already holds, or one
     acquired for the call and released when it returns, so no image is kept past the call.
     False, without calling fn, when ARCore has no image for this frame.
     */
    bool withCameraImage(const std::function<void(arcore::Image *)> &fn);

private:

    arcore::Frame *_frame;
    arcore::Image *_image;
    std::weak_ptr<VROARSessionARCore> _session;

    VROVector3f _position;
    VROMatrix4f _rotation;
    VROVector3f _imagePosition;
    VROMatrix4f _imageRotation;

    /*
     Load the image data from ARCore, and stores it in _image.
     */
    bool loadImageData();

    /*
    Retrieve the cropping rectangle to use on the rotated image data to get the cropped image
    rectangle.
    */
    void getImageCropRectangle(VROARDisplayRotation rotation, int width, int height,
                               int imageWidth, int imageHeight,
                               int *outLeft, int *outRight, int *outBottom, int *outTop);

    /*
     Crop the AR image given the current rotation, and store it in the given data buffer. The
     buffer must be large enough to fit the data (cropped image width * cropped image height * 4 bytes).
     */
    void cropImage(const uint8_t *image, int imageStride, uint8_t *outImageData);
    VROVector3f getCroppedImageSize();

};

#endif /* VROARCameraARCore_h */
