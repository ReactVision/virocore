//
//  VROARSessioniOS.cpp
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

#include "Availability.h"
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110000
#include <memory>
#include "VROARAnchor.h"
#include "VROARNode.h"
#include "VROARCameraiOS.h"
#include "VROARFrameiOS.h"
#include "VROARImageAnchor.h"
#include "VROARImageTargetiOS.h"
#include "VROARObjectAnchor.h"
#include "VROARObjectTargetiOS.h"
#include "VROARPlaneAnchor.h"
#include "VROARSessioniOS.h"
#include <sstream>
#include "VROBox.h"
#include "VROConvert.h"
#include "VRODriver.h"
#include "VROGeospatialAnchor.h"
#include "VROLog.h"
#include "VROPlatformUtil.h"
#include "VROPortal.h"
#include "VROProjector.h"
#include "VROReactVisionAuth.h"
#include "VROScene.h"
#include "VROData.h"
#include "VROTexture.h"
#include "VROTextureSubstrate.h"
#include "VROVideoTextureCacheOpenGL.h"
#include "VROVisionModel.h"
#include "VROMonocularDepthEstimator.h"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <chrono>

#import "VROCloudAnchorProviderARCore.h"
#import "VROCloudAnchorProviderReactVision.h"
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <simd/simd.h>

// ============================================================================
// VROLocationDelegate — wraps CLLocationManager for the ReactVision GPS pose
// ============================================================================

@interface VROLocationDelegate : NSObject <CLLocationManagerDelegate>
@property (nonatomic, strong) CLLocationManager *locationManager;
// Raw pointer into the owning VROARSessioniOS; cleared before the session dies.
@property (nonatomic, assign) VROGeospatialPose *poseOut;
// True while the latest didUpdateHeading callback carried a valid heading
// (headingAccuracy >= 0); false before the first one and after an invalid
// one. Not derivable from poseOut->headingAccuracy, whose default 0 would
// read as a perfect heading. A separate out-pointer rather than a field on
// VROGeospatialPose, because two VROGeospatial.h headers share that
// struct's include guard.
@property (nonatomic, assign) BOOL *headingValidOut;
// Guards the pose and heading flag this delegate writes on the main thread;
// the session reads them on the render thread. Optional.
@property (nonatomic, assign) std::mutex *poseMutex;
// WS-D: true once we've confirmed the OS will only give approximate location
// (iOS 14+ "Precise Location" off) and a temporary full-accuracy request was
// denied, is pending, or unavailable pre-iOS 14. See start's accuracyAuthorization check.
@property (nonatomic, assign) BOOL reducedAccuracy;
// Attitude against true north, for the camera-forward bearing recordings
// write. Nil when the device cannot give a true-north attitude.
@property (atomic, strong) CMMotionManager *motionManager; // read on the render thread
// The compass bearing of the back camera's forward axis, from the latest
// true-north attitude. NO when there is none, or the camera points too far up
// or down for a bearing to mean anything. Any thread.
- (BOOL)cameraForwardBearing:(double *)outDegrees;
@end

@implementation VROLocationDelegate

- (instancetype)initWithPosePtr:(VROGeospatialPose *)posePtr
                  headingValidOut:(BOOL *)headingValidPtr {
    self = [super init];
    if (self) {
        _poseOut = posePtr;
        _headingValidOut = headingValidPtr;
        _locationManager = [[CLLocationManager alloc] init];
        _locationManager.delegate = self;
        _locationManager.desiredAccuracy = kCLLocationAccuracyBest;
    }
    return self;
}

- (void)start {
    CLAuthorizationStatus status;
    if (@available(iOS 14.0, *)) {
        status = _locationManager.authorizationStatus;
    } else {
        status = [CLLocationManager authorizationStatus];
    }
    if (status == kCLAuthorizationStatusNotDetermined) {
        [_locationManager requestWhenInUseAuthorization];
    }

    // WS-D: iOS 14+ users can grant only approximate location ("Precise Location"
    // off). horizontalAccuracy then stays at the ~km scale and never crosses
    // kVROGeospatialAccuracyThresholdMeters, so getEarthTrackingState() would sit
    // in Localizing forever with no signal to the app. Request a temporary precise
    // fix and surface the outcome via reducedAccuracy so the app can show an
    // explicit error instead of a silent hang.
    // Requires an NSLocationTemporaryUsageDescriptionDictionary entry for the key
    // below in the consuming app's Info.plist — without it this call is a no-op
    // and reducedAccuracy stays true.
    if (@available(iOS 14.0, *)) {
        if (_locationManager.accuracyAuthorization == CLAccuracyAuthorizationReducedAccuracy) {
            _reducedAccuracy = YES;
            __weak VROLocationDelegate *weakSelf = self;
            [_locationManager requestTemporaryFullAccuracyAuthorizationWithPurposeKey:@"ReactVisionVPSAccuracy"
                completion:^(NSError * _Nullable error) {
                __strong VROLocationDelegate *strongSelf = weakSelf;
                if (!strongSelf) return;
                strongSelf.reducedAccuracy =
                    (strongSelf.locationManager.accuracyAuthorization == CLAccuracyAuthorizationReducedAccuracy);
                if (strongSelf.reducedAccuracy) {
                    pwarn("ReactVision: location accuracy is reduced — geospatial "
                          "tracking will never converge. Add an "
                          "NSLocationTemporaryUsageDescriptionDictionary entry for key "
                          "'ReactVisionVPSAccuracy' in Info.plist to allow requesting "
                          "temporary full accuracy.");
                }
            }];
        }
    }

    [_locationManager startUpdatingLocation];
    [_locationManager startUpdatingHeading];

    if ([CMMotionManager availableAttitudeReferenceFrames] &
            CMAttitudeReferenceFrameXTrueNorthZVertical) {
        CMMotionManager *motion = [[CMMotionManager alloc] init];
        motion.deviceMotionUpdateInterval = 1.0 / 30.0;
        [motion startDeviceMotionUpdatesUsingReferenceFrame:
                CMAttitudeReferenceFrameXTrueNorthZVertical];
        self.motionManager = motion;
    }
}

- (BOOL)cameraForwardBearing:(double *)outDegrees {
    CMDeviceMotion *motion = self.motionManager.deviceMotion;
    if (!motion) return NO;
    // The rotation matrix maps the reference frame (X true north, Y west,
    // Z up) into device axes, so its rows are the device axes in the reference
    // frame. The back camera looks along device -Z: minus the third row.
    CMRotationMatrix m = motion.attitude.rotationMatrix;
    double north = -m.m31;
    double east  =  m.m32; // -(west) of -Z
    // Below this horizontal component (about 80 degrees of pitch) the bearing
    // is noise.
    if (hypot(north, east) < 0.17) return NO;
    double deg = atan2(east, north) * 180.0 / M_PI;
    *outDegrees = deg < 0 ? deg + 360.0 : deg;
    return YES;
}

- (void)stop {
    [_locationManager stopUpdatingLocation];
    [_locationManager stopUpdatingHeading];
    CMMotionManager *motion = self.motionManager;
    self.motionManager = nil;
    [motion stopDeviceMotionUpdates];
    _poseOut = nullptr;
    _headingValidOut = nullptr;
}

- (void)locationManager:(CLLocationManager *)manager
     didUpdateLocations:(NSArray<CLLocation *> *)locations {
    if (!_poseOut || locations.count == 0) return;
    CLLocation *loc = locations.lastObject;
    // A negative horizontal accuracy means CoreLocation has no valid fix.
    if (loc.horizontalAccuracy < 0) return;
    std::unique_lock<std::mutex> lk;
    if (_poseMutex) lk = std::unique_lock<std::mutex>(*_poseMutex);
    _poseOut->latitude           = loc.coordinate.latitude;
    _poseOut->longitude          = loc.coordinate.longitude;
    _poseOut->altitude           = loc.altitude;
    _poseOut->horizontalAccuracy = fmax(0.0, loc.horizontalAccuracy);
    _poseOut->verticalAccuracy   = fmax(0.0, loc.verticalAccuracy);
    _poseOut->timestamp          = loc.timestamp.timeIntervalSince1970 * 1000.0;
}

- (void)locationManager:(CLLocationManager *)manager
       didUpdateHeading:(CLHeading *)newHeading {
    if (!_poseOut) return;
    std::unique_lock<std::mutex> lk;
    if (_poseMutex) lk = std::unique_lock<std::mutex>(*_poseMutex);
    // A negative headingAccuracy means the heading is invalid: stop reporting
    // one instead of passing it on as perfectly accurate.
    if (newHeading.headingAccuracy < 0) {
        if (_headingValidOut) {
            *_headingValidOut = NO;
        }
        return;
    }
    double deg = newHeading.trueHeading >= 0 ? newHeading.trueHeading
                                              : newHeading.magneticHeading;
    _poseOut->heading         = deg;
    _poseOut->headingAccuracy = newHeading.headingAccuracy;
    if (_headingValidOut) {
        *_headingValidOut = YES;
    }
    // Build yaw quaternion in EUS frame (rotation around Y by heading radians)
    double yaw = deg * M_PI / 180.0;
    _poseOut->quaternion = VROQuaternion(0.0f,
                                        (float)sin(yaw / 2.0),
                                        0.0f,
                                        (float)cos(yaw / 2.0));
}

- (void)locationManager:(CLLocationManager *)manager
       didFailWithError:(NSError *)error {
    // Ignore — pose stays at last known value
}

@end

#ifndef RVCCA_AVAILABLE
#  if __has_include("ReactVisionCCA/RVCCAGeospatialProvider.h")
#    define RVCCA_AVAILABLE 1
#  else
#    define RVCCA_AVAILABLE 0
#  endif
#endif
#if RVCCA_AVAILABLE
#  include "ReactVisionCCA/RVCCAGeospatialProvider.h"
#  include "ReactVisionCCA/RVCCACloudAnchorProvider.h"
#  include "ReactVisionCCA/VROVPSLocalizer.h"
#endif

#pragma mark - Lifecycle and Initialization

VROARSessioniOS::VROARSessioniOS(VROTrackingType trackingType,
                                 VROWorldAlignment worldAlignment,
                                 std::shared_ptr<VRODriver> driver)
    : VROARSession(trackingType, worldAlignment),
      _sessionPaused(true),
      _monocularDepthEnabled(false),
      _preferMonocularDepth(false),
      _monocularDepthLoading(false),
      _monocularDepthScale(1.0f),
      _monocularDepthTargetFPS(0),
      _frontCameraEnabled(false),
      _needsGeospatialModeApply(false),
      _driver(driver)
#if RVCCA_AVAILABLE
      , _vpsLocalizerRV(std::make_shared<ReactVisionCCA::VROVPSLocalizer>())
#endif
{

  if (@available(iOS 11.0, *)) {
    _session = [[ARSession alloc] init];
  } else {
    pabort("ARKit not available on this OS");
  }
  _background = std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                             VROTextureInternalFormat::YCBCR);
  _videoTextureCache = std::dynamic_pointer_cast<VROVideoTextureCacheOpenGL>(
      driver->newVideoTextureCache());

  updateTrackingType(trackingType);
}

VROARSessioniOS::~VROARSessioniOS() {
    // Pause the ARKit session to stop processing
    if (_session && !_sessionPaused) {
        [_session pause];
        _sessionPaused = true;
    }

    // Clear the delegate to prevent callbacks during destruction
    if (_session) {
        _session.delegate = nil;
    }

    // Clear current frame
    _currentFrame.reset();

    // Clear all anchors
    _anchors.clear();
    _nativeAnchorMap.clear();

    // Clear background texture
    _background.reset();

    // Clear video texture cache (releases CVOpenGLESTextureCache)
    _videoTextureCache.reset();

    // Clear vision model
    _visionModel.reset();

    // Clear monocular depth estimator (releases CoreML model and resources)
    // This is critical to prevent memory leaks when AR session is destroyed
    _monocularDepthEnabled = false;
    if (_monocularDepthEstimator) {
        _monocularDepthEstimator.reset();
    }

#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
    // Clear image detection resources
    if (_arKitImageDetectionSet) {
        [_arKitImageDetectionSet removeAllObjects];
        _arKitImageDetectionSet = nil;
    }
    _arKitReferenceImageMap.clear();
#endif

#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
    // Clear object detection resources
    if (_arKitObjectDetectionSet) {
        [_arKitObjectDetectionSet removeAllObjects];
        _arKitObjectDetectionSet = nil;
    }
    _arKitReferenceObjectMap.clear();
#endif

    // Release ARKit objects
    _sessionConfiguration = nil;
    _delegateAR = nil;
    _session = nil;
}

void VROARSessioniOS::setTrackingType(VROTrackingType trackingType) {
  if (trackingType == _trackingType) {
    return;
  }

  updateTrackingType(trackingType);
  pause();
  run();
}

// Front-camera AR config provider, supplied at runtime by the optional
// @reactvision/react-viro-face-tracking module. ViroKit never references the
// ARKit face-tracking / TrueDepth API itself. The ObjC registration host lives
// in VROFrontCameraProvider.{h,mm}.
static VROARSessioniOS::VROARFrontCameraConfigProvider sFrontCameraConfigProvider = nil;

void VROARSessioniOS::setFrontCameraConfigProvider(VROARSessioniOS::VROARFrontCameraConfigProvider provider) {
    sFrontCameraConfigProvider = provider;
}

void VROARSessioniOS::setFrontCameraEnabled(bool enabled) {
    _frontCameraEnabled = enabled;
    NSLog(@"Front-camera AR: %s", enabled ? "YES" : "NO");
    // Re-compute the session configuration with the new flag applied.
    updateTrackingType(_trackingType);
}

void VROARSessioniOS::updateTrackingType(VROTrackingType trackingType) {
  _trackingType = trackingType;

  // Front-camera AR — supplied by an optional external provider. ViroKit itself
  // does not reference the ARKit face-tracking / TrueDepth API; the provider (if
  // registered) returns a ready-to-run front-camera ARConfiguration.
  if (_frontCameraEnabled) {
    if (sFrontCameraConfigProvider != nil) {
      ARConfiguration *frontConfig = sFrontCameraConfigProvider();
      if (frontConfig != nil) {
        NSLog(@"Front-camera AR configuration provided by external module");
        _sessionConfiguration = frontConfig;
        return;
      }
      NSLog(@"Front-camera config provider returned nil (unsupported device) — falling through to world tracking");
    } else {
      NSLog(@"Front-camera AR requested but no provider registered — install @reactvision/react-viro-face-tracking. Falling through to world tracking.");
    }
  }

  if (_bodyTrackingEnabled && getTrackingType() == VROTrackingType::DOF6) {
    if (@available(iOS 14.0, *)) {
      if (ARBodyTrackingConfiguration.isSupported) {
        ARBodyTrackingConfiguration *config = [[ARBodyTrackingConfiguration alloc] init];
        config.planeDetection = _planeDetection;
        config.lightEstimationEnabled = YES;
        config.automaticSkeletonScaleEstimationEnabled = YES;
        config.worldAlignment =
            getWorldAlignment() == VROWorldAlignment::Camera ? ARWorldAlignmentCamera
            : getWorldAlignment() == VROWorldAlignment::GravityAndHeading ? ARWorldAlignmentGravityAndHeading
            : ARWorldAlignmentGravity;
        if (!_arKitImageDetectionSet) {
          _arKitImageDetectionSet = [[NSMutableSet alloc] init];
        }
        config.detectionImages = _arKitImageDetectionSet;
        // Explicit for the reason given below for world tracking.
        if (@available(iOS 26.0, *)) {
          NSArray<ARVideoFormat *> *formats = ARBodyTrackingConfiguration.supportedVideoFormats;
          if (formats.count > 0) {
            config.videoFormat = formats.firstObject;
          }
        }
        _sessionConfiguration = config;
        return;
      }
    }
    NSLog(@"Body tracking is not supported on this device: world tracking instead");
  }

  if (getTrackingType() == VROTrackingType::DOF3) {
    NSLog(@"DOF3 tracking configuration");

    _sessionConfiguration = [[AROrientationTrackingConfiguration alloc] init];
    _sessionConfiguration.lightEstimationEnabled = YES;
  } else {
    NSLog(@"DOF6 tracking configuration");

    // The scene sets its anchor detection when the session is injected into it. The
    // planes and targets already asked for carry over to a new configuration.
    ARWorldTrackingConfiguration *config =
        [[ARWorldTrackingConfiguration alloc] init];
    config.planeDetection = _planeDetection;
    config.lightEstimationEnabled = YES;
    switch (getWorldAlignment()) {
    case VROWorldAlignment::Camera:
      config.worldAlignment = ARWorldAlignmentCamera;
      break;
    case VROWorldAlignment::GravityAndHeading:
      config.worldAlignment = ARWorldAlignmentGravityAndHeading;
      break;
    case VROWorldAlignment::Gravity:
    default:
      config.worldAlignment = ARWorldAlignmentGravity;
      break;
    }

#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
    if (@available(iOS 11.3, *)) {
      if (!_arKitImageDetectionSet) {
        _arKitImageDetectionSet = [[NSMutableSet alloc] init];
      }
      config.detectionImages = _arKitImageDetectionSet;
    }
#endif

#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
    if (@available(iOS 12.0, *)) {
      if (!_arKitObjectDetectionSet) {
        _arKitObjectDetectionSet = [[NSMutableSet alloc] init];
      }
      config.detectionObjects = _arKitObjectDetectionSet;
    }
#endif

    // Enable scene reconstruction (ARMeshAnchor) on LiDAR-capable devices.
    // ARKit accumulates the mesh persistently across the session, which is consumed
    // by VROARWorldMesh::generateMeshAnchorMesh() as the primary world-mesh source.
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 130400
    if (@available(iOS 13.4, *)) {
      if ([ARWorldTrackingConfiguration
              supportsSceneReconstruction:ARSceneReconstructionMesh]) {
        config.sceneReconstruction = ARSceneReconstructionMesh;
        pinfo("VROARSession: ARSceneReconstructionMesh enabled (LiDAR device)");
      }
    }
#endif

    // iOS 26 changed AVCapturePhotoOutput internals: ARKit's auto-selected video format
    // can have maxPhotoDimensions not present in supportedMaxPhotoDimensions, causing an
    // NSInvalidArgumentException in ARSession runWithConfiguration. Explicitly selecting
    // the first format from supportedVideoFormats avoids the problematic auto-selection.
    if (@available(iOS 26.0, *)) {
      NSArray<ARVideoFormat *> *formats = ARWorldTrackingConfiguration.supportedVideoFormats;
      if (formats.count > 0) {
        config.videoFormat = formats.firstObject;
      }
    }

    if (@available(iOS 14.0, *)) {
      config.frameSemantics = (ARFrameSemantics)computeNeededFrameSemantics();
    }

    _sessionConfiguration = config;
  }
}

void VROARSessioniOS::run() {
  _sessionPaused = false;
  std::shared_ptr<VROARSessioniOS> shared = shared_from_this();
  _delegateAR = [[VROARKitSessionDelegate alloc] initWithSession:shared];
  _session.delegate = _delegateAR;

  @try {
    [_session runWithConfiguration:_sessionConfiguration];
  } @catch (NSException *e) {
    // iOS 26: ARKit can throw NSInvalidArgumentException during camera setup
    // (AVCapturePhotoOutput maxPhotoDimensions not in supportedMaxPhotoDimensions).
    // Fall back to running without an explicit videoFormat.
    pinfo("ARSession runWithConfiguration threw %s: %s — retrying without videoFormat",
          e.name.UTF8String, e.reason.UTF8String);
    if ([_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
      ((ARWorldTrackingConfiguration *)_sessionConfiguration).videoFormat =
          ARWorldTrackingConfiguration.supportedVideoFormats.lastObject;
    }
    [_session runWithConfiguration:_sessionConfiguration];
  }

  // Apply pending geospatial mode if it was set before session started
  if (_needsGeospatialModeApply && _cloudAnchorProviderARCore) {
    pinfo("Applying pending geospatial mode after session start");
    [_cloudAnchorProviderARCore setGeospatialModeEnabled:YES];
    _needsGeospatialModeApply = false;
  }
}

void VROARSessioniOS::rerunIfRunning() {
  if (!_sessionPaused) {
    [_session runWithConfiguration:_sessionConfiguration];
  }
}

void VROARSessioniOS::pause() {
  _sessionPaused = true;
  [_session pause];
}

bool VROARSessioniOS::isReady() const {
  return getScene() != nullptr && _currentFrame.get() != nullptr;
}

void VROARSessioniOS::resetSession(bool resetTracking, bool removeAnchors) {
  if (_session && (resetTracking || removeAnchors)) {
    NSUInteger options =
        ((resetTracking ? ARSessionRunOptionResetTracking : 0) |
         (removeAnchors ? ARSessionRunOptionRemoveExistingAnchors : 0));
    [_session runWithConfiguration:_sessionConfiguration options:options];
  }
}

#pragma mark - Settings

void VROARSessioniOS::setScene(std::shared_ptr<VROScene> scene) {
  VROARSession::setScene(scene);
}

void VROARSessioniOS::setDelegate(
    std::shared_ptr<VROARSessionDelegate> delegate) {
  VROARSession::setDelegate(delegate);
  // When we add a new delegate, notify it of all the anchors we've found thus
  // far
  if (delegate) {
    for (auto it = _anchors.begin(); it != _anchors.end(); it++) {
      delegate->anchorWasDetected(*it);
    }
  }
}

void VROARSessioniOS::setAutofocus(bool enabled) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  if (@available(iOS 11.3, *)) {
    if ([_sessionConfiguration
            isKindOfClass:[ARWorldTrackingConfiguration class]]) {
      ((ARWorldTrackingConfiguration *)_sessionConfiguration).autoFocusEnabled =
          enabled;
      rerunIfRunning();
    }
  }
#endif
}

void VROARSessioniOS::setVideoQuality(VROVideoQuality quality) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  if (@available(iOS 11.3, *)) {
    if ([_sessionConfiguration
            isKindOfClass:[ARWorldTrackingConfiguration class]]) {
      NSArray<ARVideoFormat *> *videoFormats =
          ARWorldTrackingConfiguration.supportedVideoFormats;
      int numberOfSupportedVideoFormats = (int)[videoFormats count];
      // Since iOS 12, ARWorldTrackingConfiguration.supportedVideoFormats
      // started returning 0 //// supportedVideoFormats here, for simulator
      // targets. In that case, we'll skip the following and run session with
      // default videoformat value
      if (numberOfSupportedVideoFormats > 0) {
        if (quality == VROVideoQuality::High) {
          ARVideoFormat *highestFormat;
          float high = 0;
          for (ARVideoFormat *format in videoFormats) {
            if (format.imageResolution.height > high) {
              high = format.imageResolution.height;
              highestFormat = format;
            }
          }
          ((ARWorldTrackingConfiguration *)_sessionConfiguration).videoFormat =
              highestFormat;
        } else {
          ARVideoFormat *lowestFormat;
          float low = CGFLOAT_MAX;
          for (ARVideoFormat *format in videoFormats) {
            if (format.imageResolution.height < low) {
              low = format.imageResolution.height;
              lowestFormat = format;
            }
          }
          ((ARWorldTrackingConfiguration *)_sessionConfiguration).videoFormat =
              lowestFormat;
        }
      }
    }
    rerunIfRunning();
  }
#endif
}

void VROARSessioniOS::setViewport(VROViewport viewport) {
  _viewport = viewport;
}

void VROARSessioniOS::setOrientation(VROCameraOrientation orientation) {
  _orientation = orientation;
}

void VROARSessioniOS::setWorldOrigin(VROMatrix4f relativeTransform) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  if (@available(iOS 11.3, *)) {
    if (_session) {
      [_session setWorldOrigin:VROConvert::toMatrixFloat4x4(relativeTransform)];
    }
  }
#endif
}

void VROARSessioniOS::setNumberOfTrackedImages(int numImages) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
  if (@available(iOS 12.0, *)) {
    if (_session && _sessionConfiguration) {
      if ([_sessionConfiguration
              isKindOfClass:[ARWorldTrackingConfiguration class]]) {
        ((ARWorldTrackingConfiguration *)_sessionConfiguration)
            .maximumNumberOfTrackedImages = numImages;
      } else if ([_sessionConfiguration
                     isKindOfClass:[ARBodyTrackingConfiguration class]]) {
        ((ARBodyTrackingConfiguration *)_sessionConfiguration)
            .maximumNumberOfTrackedImages = numImages;
      } else if ([_sessionConfiguration
                     isKindOfClass:[ARImageTrackingConfiguration class]]) {
        ((ARImageTrackingConfiguration *)_sessionConfiguration)
            .maximumNumberOfTrackedImages = numImages;
      }
      rerunIfRunning();
    }
  }
#endif
}

#pragma mark - Anchors

bool VROARSessioniOS::setAnchorDetection(std::set<VROAnchorDetection> types) {
  _planeDetection = ARPlaneDetectionNone;
  if (types.find(VROAnchorDetection::PlanesHorizontal) != types.end()) {
    _planeDetection |= ARPlaneDetectionHorizontal;
  }
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  if (@available(iOS 11.3, *)) {
    if (types.find(VROAnchorDetection::PlanesVertical) != types.end()) {
      _planeDetection |= ARPlaneDetectionVertical;
    }
  }
#endif

  // World and body tracking detect planes.
  if ([_sessionConfiguration respondsToSelector:@selector(setPlaneDetection:)]) {
    ((ARWorldTrackingConfiguration *)_sessionConfiguration).planeDetection = _planeDetection;
  }

  rerunIfRunning();
  return true;
}

#pragma mark - Body tracking

bool VROARSessioniOS::isBodyTrackingSupported() {
  if (@available(iOS 14.0, *)) {
    return ARBodyTrackingConfiguration.isSupported;
  }
  return false;
}

void VROARSessioniOS::setBodyTrackingEnabled(bool enabled) {
  if (enabled == _bodyTrackingEnabled) {
    return;
  }
  _bodyTrackingEnabled = enabled;
  updateTrackingType(_trackingType);
}

std::vector<VROARSessioniOS::Body> VROARSessioniOS::getBodies() const {
  std::vector<Body> bodies;
  if (!_bodyTrackingEnabled) {
    return bodies;
  }
  if (@available(iOS 14.0, *)) {
    // The joints a stick figure needs, of the 91 ARKit has: the rest are the points in
    // between and the fingers and face, which it does not track.
    static const struct { const char *name; const char *parent; const char *native; } kJoints[] = {
      { "hips", nullptr, "hips_joint" },
      { "spine", "hips", "spine_4_joint" },
      { "chest", "spine", "spine_7_joint" },
      { "neck", "chest", "neck_1_joint" },
      { "head", "neck", "head_joint" },
      { "leftShoulder", "chest", "left_arm_joint" },
      { "leftElbow", "leftShoulder", "left_forearm_joint" },
      { "leftHand", "leftElbow", "left_hand_joint" },
      { "rightShoulder", "chest", "right_arm_joint" },
      { "rightElbow", "rightShoulder", "right_forearm_joint" },
      { "rightHand", "rightElbow", "right_hand_joint" },
      { "leftHip", "hips", "left_upLeg_joint" },
      { "leftKnee", "leftHip", "left_leg_joint" },
      { "leftFoot", "leftKnee", "left_foot_joint" },
      { "rightHip", "hips", "right_upLeg_joint" },
      { "rightKnee", "rightHip", "right_leg_joint" },
      { "rightFoot", "rightKnee", "right_foot_joint" },
    };
    for (ARAnchor *anchor in _session.currentFrame.anchors) {
      if (![anchor isKindOfClass:[ARBodyAnchor class]]) {
        continue;
      }
      ARBodyAnchor *native = (ARBodyAnchor *)anchor;
      Body body;
      body.id = std::string(native.identifier.UUIDString.UTF8String);
      body.tracked = native.isTracked;
      body.scale = native.estimatedScaleFactor;
      ARSkeleton3D *skeleton = native.skeleton;
      NSArray<NSString *> *names = skeleton.definition.jointNames;
      for (const auto &joint : kJoints) {
        NSUInteger index = [names indexOfObject:@(joint.native)];
        if (index == NSNotFound || index >= skeleton.jointCount) {
          continue;
        }
        // The skeleton keeps ARKit's default height, so the person's scale goes on the
        // joint's offset from the hips.
        simd_float4x4 model = skeleton.jointModelTransforms[index];
        model.columns[3].x *= body.scale;
        model.columns[3].y *= body.scale;
        model.columns[3].z *= body.scale;
        body.joints.push_back({ joint.name, joint.parent,
            VROConvert::toMatrix4f(simd_mul(native.transform, model)) });
      }
      bodies.push_back(body);
    }
  }
  return bodies;
}

void VROARSessioniOS::setCloudAnchorProvider(VROCloudAnchorProvider provider) {
  _cloudAnchorProvider = provider;

  if (provider == VROCloudAnchorProvider::ARCore) {
    // Tear down ReactVision provider if switching away from it
    if (_cloudAnchorProviderRV != nil) {
      [_cloudAnchorProviderRV cancelAllOperations];
      _cloudAnchorProviderRV = nil;
    }
    // Initialize ARCore cloud anchor provider if not already done
    if (_cloudAnchorProviderARCore == nil) {
      if ([VROCloudAnchorProviderARCore isAvailable]) {
        _cloudAnchorProviderARCore = [[VROCloudAnchorProviderARCore alloc] init];
        if (_cloudAnchorProviderARCore) {
          pinfo("ARCore Cloud Anchor provider initialized successfully");
        } else {
          pwarn("Failed to initialize ARCore Cloud Anchor provider. Check GARAPIKey in Info.plist.");
        }
      } else {
        pwarn("ARCore SDK not available. Add ARCore/CloudAnchors pod to enable cloud anchors.");
      }
    }

  } else if (provider == VROCloudAnchorProvider::ReactVision) {
    // Tear down ARCore provider if switching away from it
    if (_cloudAnchorProviderARCore != nil) {
      [_cloudAnchorProviderARCore cancelAllOperations];
      _cloudAnchorProviderARCore = nil;
    }
    NSString *apiKey    = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"RVApiKey"];
    NSString *projectId = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"RVProjectId"];
    NSString *endpoint  = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"RVEndpoint"];
    BOOL hasManifestCredentials = apiKey.length && projectId.length;

    // Not fatal: a session set later creates the provider on the next request.
    std::string rvError;
    if (ensureReactVisionProvider(rvError) == nil) {
      pwarn("ReactVision Cloud Anchors unavailable until a session or key exists: %s",
            rvError.c_str());
    }

#if RVCCA_AVAILABLE
    // The geospatial provider stays on the key.
    if (hasManifestCredentials) {
      // Also initialize the geospatial metadata provider so rvFindNearbyGeospatialAnchors,
      // rvGetGeospatialAnchor, etc. work whenever provider="reactvision" is set.
      // Do NOT enable ARCore/GAR geospatial mode — that belongs to provider="arcore".
      if (!_geospatialProviderRV) {
        ReactVisionCCA::RVCCAGeospatialProvider::Config cfg;
        cfg.apiKey    = std::string([apiKey UTF8String]);
        cfg.projectId = std::string([projectId UTF8String]);
        if (endpoint.length) cfg.endpoint = std::string([endpoint UTF8String]);
        _rvGeoProjectId = cfg.projectId;
        _geospatialProviderRV = std::make_shared<ReactVisionCCA::RVCCAGeospatialProvider>(cfg);
        pinfo("ReactVision Geospatial provider initialized via setCloudAnchorProvider");
      }
    }
#endif

  } else {
    // VROCloudAnchorProvider::None — tear down all providers
    if (_cloudAnchorProviderARCore != nil) {
      [_cloudAnchorProviderARCore cancelAllOperations];
      _cloudAnchorProviderARCore = nil;
    }
    if (_cloudAnchorProviderRV != nil) {
      [_cloudAnchorProviderRV cancelAllOperations];
      _cloudAnchorProviderRV = nil;
    }
  }
}

VROCloudAnchorProviderReactVision *VROARSessioniOS::ensureReactVisionProvider(std::string &error) {
  if (_cloudAnchorProvider != VROCloudAnchorProvider::ReactVision) {
    error = "ReactVision cloud anchor provider not selected: set provider=\"reactvision\" on the navigator";
    return nil;
  }

  NSString *apiKey    = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"RVApiKey"];
  NSString *projectId = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"RVProjectId"];
  bool hasSession = VROReactVisionAuth::get().hasSession();

  // Checked on every request, not only at creation: after clearSession() a
  // provider built on the session would otherwise send unauthenticated requests.
  if (!VROReactVisionAuth::get().hasCredentials(apiKey.length ? apiKey.UTF8String : "")) {
    error = VROReactVisionAuth::kNoCredentialsError;
    return nil;
  }

  if (_cloudAnchorProviderRV == nil) {
    if (!hasSession && !projectId.length) {
      error = "RVProjectId missing from Info.plist and no session set";
      return nil;
    }
    NSString *endpoint = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"RVEndpoint"];
    _cloudAnchorProviderRV = [[VROCloudAnchorProviderReactVision alloc]
        initWithApiKey:apiKey projectId:projectId endpoint:endpoint];
    if (_cloudAnchorProviderRV == nil) {
      error = "ReactVision cloud anchor provider not available";
      return nil;
    }
    pinfo("ReactVision Cloud Anchor provider initialized successfully");

#if RVCCA_AVAILABLE
    // GPS for getCameraGeospatialPose() and the fix a hosted anchor records. Key
    // only: it asks for location permission the first time, which on a session
    // would be on opening any AR view, and the geospatial provider needs the key
    // anyway. An anchor hosted on a session carries no location.
    if (!_rvLocationDelegate && apiKey.length && projectId.length) {
      _rvLocationDelegate = [[VROLocationDelegate alloc]
                              initWithPosePtr:&_lastKnownGPSPose
                              headingValidOut:&_hasReceivedHeadingFix];
      [(VROLocationDelegate *)_rvLocationDelegate setPoseMutex:&_gpsPoseMutex];
      [(VROLocationDelegate *)_rvLocationDelegate start];
    }
#endif
  }
  return _cloudAnchorProviderRV;
}

void VROARSessioniOS::addAnchor(std::shared_ptr<VROARAnchor> anchor) {
  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (!delegate) {
    return;
  }

  delegate->anchorWasDetected(anchor);
  _anchors.push_back(anchor);
}

std::shared_ptr<VROARNode> VROARSessioniOS::createAnchoredNode(VROVector3f position) {
  if (!_session) {
    return nullptr;
  }
  matrix_float4x4 transform = matrix_identity_float4x4;
  transform.columns[3] = simd_make_float4(position.x, position.y, position.z, 1);
  ARAnchor *nativeAnchor = [[ARAnchor alloc] initWithTransform:transform];

  std::shared_ptr<VROARNode> node = std::make_shared<VROARNode>();
  node->setPositionAtomic(position);
  node->computeTransformsAtomic({}, {});

  std::shared_ptr<VROARAnchor> anchor = std::make_shared<VROARAnchor>();
  anchor->setId(std::string([nativeAnchor.identifier.UUIDString UTF8String]));
  anchor->setTransform(VROConvert::toMatrix4f(transform));
  anchor->setARNode(node);
  node->setAnchor(anchor);

  // ARKit reports a plain ARAnchor without a Viro anchor (addAnchor(ARAnchor *)
  // skips it), so register this one for its updates. The renderer queue runs this
  // before any ARKit callback for the anchor, which is queued after it.
  std::weak_ptr<VROARSessioniOS> session_w = shared_from_this();
  VROPlatformDispatchAsyncRenderer([session_w, anchor] {
    std::shared_ptr<VROARSessioniOS> session = session_w.lock();
    if (!session) {
      return;
    }
    session->_nativeAnchorMap[anchor->getId()] = anchor;
    session->addAnchor(anchor);
  });
  if (!_anchoredNodeAnchors) {
    _anchoredNodeAnchors = [NSMutableDictionary dictionary];
  }
  _anchoredNodeAnchors[nativeAnchor.identifier.UUIDString] = nativeAnchor;
  [_session addAnchor:nativeAnchor];
  return node;
}

void VROARSessioniOS::removeAnchoredNode(std::shared_ptr<VROARNode> node) {
  std::shared_ptr<VROARAnchor> anchor = node ? node->getAnchor() : nullptr;
  if (!anchor) {
    return;
  }
  node->setAnchor(nullptr);

  // The ARAnchor kept at creation: looking it up in the current frame finds nothing
  // while the session is paused, and the anchor would stay in ARKit.
  NSString *anchorId = @(anchor->getId().c_str());
  ARAnchor *nativeAnchor = _anchoredNodeAnchors[anchorId];
  if (nativeAnchor) {
    [_session removeAnchor:nativeAnchor];
    [_anchoredNodeAnchors removeObjectForKey:anchorId];
  }

  // Removed here as well, since an anchor ARKit has not reported yet gets no
  // removal callback; a later callback finds nothing and does nothing.
  std::weak_ptr<VROARSessioniOS> session_w = shared_from_this();
  VROPlatformDispatchAsyncRenderer([session_w, anchor] {
    anchor->setARNode(nullptr);
    std::shared_ptr<VROARSessioniOS> session = session_w.lock();
    if (session) {
      session->removeAnchor(anchor);
    }
  });
}

void VROARSessioniOS::removeAnchor(std::shared_ptr<VROARAnchor> anchor) {
  _anchors.erase(
      std::remove_if(_anchors.begin(), _anchors.end(),
                     [anchor](std::shared_ptr<VROARAnchor> candidate) {
                       return candidate == anchor;
                     }),
      _anchors.end());

  auto it = _nativeAnchorMap.find(anchor->getId());
  if (it != _nativeAnchorMap.end()) {
    _nativeAnchorMap.erase(it);
  }

  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (delegate) {
    delegate->anchorWasRemoved(anchor);
  }
}

void VROARSessioniOS::updateAnchor(std::shared_ptr<VROARAnchor> anchor) {
  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (delegate) {
    delegate->anchorWillUpdate(anchor);
  }
  anchor->updateNodeTransform();
  if (delegate) {
    delegate->anchorDidUpdate(anchor);
  }
}

void VROARSessioniOS::hostCloudAnchor(
    std::shared_ptr<VROARAnchor> anchor,
    int ttlDays,
    std::function<void(std::shared_ptr<VROARAnchor>)> onSuccess,
    std::function<void(std::string error)> onFailure) {

  // ---- ReactVision path ----
  if (_cloudAnchorProvider == VROCloudAnchorProvider::ReactVision) {
    std::string rvError;
    if (ensureReactVisionProvider(rvError) == nil) {
      // The state suffix lets the bridge report ErrorNotAuthorized rather than
      // ErrorInternal when the app is signed out.
      if (rvError == VROReactVisionAuth::kNoCredentialsError) rvError += "|ErrorNotAuthorized";
      if (onFailure) onFailure(rvError);
      return;
    }

    // Get the current native ARFrame for feature extraction
    ARFrame *arFrame = nil;
    if (_currentFrame) {
      VROARFrameiOS *frameiOS = (VROARFrameiOS *)_currentFrame.get();
      arFrame = frameiOS->getARFrame();
    }
    if (!arFrame) {
      if (onFailure) onFailure("No AR frame available for feature extraction.");
      return;
    }

    // Build a synthetic ARAnchor from the VROARAnchor's world transform
    VROMatrix4f mat = anchor->getTransform();
    simd_float4x4 sim;
    sim.columns[0] = simd_make_float4(mat[0], mat[1], mat[2],  mat[3]);
    sim.columns[1] = simd_make_float4(mat[4], mat[5], mat[6],  mat[7]);
    sim.columns[2] = simd_make_float4(mat[8], mat[9], mat[10], mat[11]);
    sim.columns[3] = simd_make_float4(mat[12],mat[13],mat[14], mat[15]);
    ARAnchor *syntheticAnchor = [[ARAnchor alloc] initWithTransform:sim];

    // Improvement 3: pass the latest GPS fix before hosting so the C++ provider
    // embeds real coordinates in the cloud anchor create request.
    if (_lastKnownGPSPose.latitude != 0.0 || _lastKnownGPSPose.longitude != 0.0) {
      [_cloudAnchorProviderRV setLastKnownLocationLat:_lastKnownGPSPose.latitude
                                            longitude:_lastKnownGPSPose.longitude
                                             altitude:_lastKnownGPSPose.altitude];
    }

    std::shared_ptr<VROARAnchor> anchorCopy = anchor;
    [_cloudAnchorProviderRV hostAnchor:syntheticAnchor
                                 frame:arFrame
                               ttlDays:ttlDays
                             onSuccess:^(NSString *cloudAnchorId) {
      anchorCopy->setCloudAnchorId(std::string([cloudAnchorId UTF8String]));
      if (onSuccess) onSuccess(anchorCopy);
    }
                             onFailure:^(NSString *error) {
      if (onFailure) onFailure(std::string([error UTF8String]));
    }];
    return;
  }

  // ---- ARCore path (original) ----
  if (_cloudAnchorProvider == VROCloudAnchorProvider::None) {
    if (onFailure) {
      onFailure("Cloud anchor provider not configured. Set cloudAnchorProvider='arcore' or 'reactvision' to enable.");
    }
    return;
  }

  if (_cloudAnchorProviderARCore == nil) {
    if (onFailure) {
      onFailure("ARCore Cloud Anchor provider not initialized. Ensure ARCore SDK is available.");
    }
    return;
  }

  // Validate TTL: ARCore supports 1-365 days
  if (ttlDays < 1) {
    ttlDays = 1;
  } else if (ttlDays > 365) {
    ttlDays = 365;
  }

  // Find the native ARKit anchor for this VROARAnchor
  ARAnchor *nativeAnchor = nil;
  std::string anchorId = anchor->getId();

  // Search through the current ARKit anchors
  if (_currentFrame) {
    VROARFrameiOS *frameiOS = (VROARFrameiOS *)_currentFrame.get();
    ARFrame *arFrame = frameiOS->getARFrame();
    if (arFrame) {
      for (ARAnchor *arAnchor in arFrame.anchors) {
        if (std::string([[arAnchor.identifier UUIDString] UTF8String]) == anchorId) {
          nativeAnchor = arAnchor;
          break;
        }
      }
    }
  }

  if (!nativeAnchor) {
    if (onFailure) {
      onFailure("Could not find native ARKit anchor for hosting.");
    }
    return;
  }

  // Create weak reference to self for callback
  std::weak_ptr<VROARSessioniOS> weakSelf = shared_from_this();
  std::shared_ptr<VROARAnchor> anchorCopy = anchor;

  [_cloudAnchorProviderARCore hostAnchor:nativeAnchor
                                 ttlDays:ttlDays
                               onSuccess:^(NSString *cloudAnchorId, ARAnchor *resolvedAnchor) {
    auto strongSelf = weakSelf.lock();
    if (!strongSelf) return;

    // Update the anchor with the cloud anchor ID
    anchorCopy->setCloudAnchorId(std::string([cloudAnchorId UTF8String]));

    if (onSuccess) {
      onSuccess(anchorCopy);
    }
  }
                               onFailure:^(NSString *error) {
    if (onFailure) {
      onFailure(std::string([error UTF8String]));
    }
  }];
}

bool VROARSessioniOS::getCloudAnchorStatus(std::string &message, float &progress) {
#if RVCCA_AVAILABLE
  if (_cloudAnchorProviderRV == nil) return false;
  auto provider = [_cloudAnchorProviderRV cppProvider];
  if (!provider) return false;

  // One operation at a time in practice, and the first is the one a caller is
  // waiting on: a second resolve of the same anchor replaces nothing, it queues.
  std::vector<std::string> ids = provider->getActiveOperations();
  if (ids.empty()) return false;

  auto status = provider->getOperationStatus(ids.front());
  message  = status.message;
  progress = status.progress;
  return true;
#else
  return false;
#endif
}

void VROARSessioniOS::resolveCloudAnchor(
    std::string cloudAnchorId,
    std::function<void(std::shared_ptr<VROARAnchor> anchor)> onSuccess,
    std::function<void(std::string error)> onFailure) {

  // ---- ReactVision path ----
  if (_cloudAnchorProvider == VROCloudAnchorProvider::ReactVision) {
    std::string rvError;
    if (ensureReactVisionProvider(rvError) == nil) {
      // The state suffix lets the bridge report ErrorNotAuthorized rather than
      // ErrorInternal when the app is signed out.
      if (rvError == VROReactVisionAuth::kNoCredentialsError) rvError += "|ErrorNotAuthorized";
      if (onFailure) onFailure(rvError);
      return;
    }

    // No frame check here, and none wanted. Localisation runs off updateFrame's
    // per-frame updateWithFrame:, so the frame argument below is ignored and a
    // resolve issued before ARKit's first frame is simply early, not doomed.
    // Gating on it failed every join that mounted with the anchor id already
    // known, which is the usual way a second device joins. Android's path has
    // never had the check.
    NSString *cloudIdNS = [NSString stringWithUTF8String:cloudAnchorId.c_str()];
    std::weak_ptr<VROARSessioniOS> weakSelf = shared_from_this();
    std::string cloudIdCopy = cloudAnchorId;

    [_cloudAnchorProviderRV resolveCloudAnchorWithId:cloudIdNS
                                               frame:nil
                                           onSuccess:^(NSString * /*resolvedId*/, simd_float4x4 transform) {
      auto strongSelf = weakSelf.lock();
      if (!strongSelf) return;

      auto viroAnchor = std::make_shared<VROARAnchor>();
      viroAnchor->setId(cloudIdCopy);
      viroAnchor->setCloudAnchorId(cloudIdCopy);
      // Build VROMatrix4f from simd column-major transform
      float m[16];
      m[0]=transform.columns[0].x; m[1]=transform.columns[0].y;
      m[2]=transform.columns[0].z; m[3]=transform.columns[0].w;
      m[4]=transform.columns[1].x; m[5]=transform.columns[1].y;
      m[6]=transform.columns[1].z; m[7]=transform.columns[1].w;
      m[8]=transform.columns[2].x; m[9]=transform.columns[2].y;
      m[10]=transform.columns[2].z;m[11]=transform.columns[2].w;
      m[12]=transform.columns[3].x;m[13]=transform.columns[3].y;
      m[14]=transform.columns[3].z;m[15]=transform.columns[3].w;
      viroAnchor->setTransform(VROMatrix4f(m));
      strongSelf->addAnchor(viroAnchor);
      if (onSuccess) onSuccess(viroAnchor);
    }
                                           onFailure:^(NSString *error) {
      if (onFailure) onFailure(std::string([error UTF8String]));
    }];
    return;
  }

  // ---- ARCore path (original) ----
  if (_cloudAnchorProvider == VROCloudAnchorProvider::None) {
    if (onFailure) {
      onFailure("Cloud anchor provider not configured. Set cloudAnchorProvider='arcore' or 'reactvision' to enable.");
    }
    return;
  }

  if (_cloudAnchorProviderARCore == nil) {
    if (onFailure) {
      onFailure("ARCore Cloud Anchor provider not initialized. Ensure ARCore SDK is available.");
    }
    return;
  }

  NSString *cloudIdNS = [NSString stringWithUTF8String:cloudAnchorId.c_str()];
  std::weak_ptr<VROARSessioniOS> weakSelf = shared_from_this();
  std::string cloudIdCopy = cloudAnchorId;

  [_cloudAnchorProviderARCore resolveAnchor:cloudIdNS
                                  onSuccess:^(NSString *resolvedCloudId, ARAnchor *resolvedAnchor) {
    auto strongSelf = weakSelf.lock();
    if (!strongSelf) return;

    // Create a VROARAnchor from the resolved ARKit anchor
    std::shared_ptr<VROARAnchor> viroAnchor = std::make_shared<VROARAnchor>();
    viroAnchor->setId(std::string([[resolvedAnchor.identifier UUIDString] UTF8String]));
    viroAnchor->setCloudAnchorId(cloudIdCopy);
    viroAnchor->setTransform(VROConvert::toMatrix4f(resolvedAnchor.transform));

    // Add the anchor to the session
    strongSelf->addAnchor(viroAnchor);

    if (onSuccess) {
      onSuccess(viroAnchor);
    }
  }
                                  onFailure:^(NSString *error) {
    if (onFailure) {
      onFailure(std::string([error UTF8String]));
    }
  }];
}

#pragma mark - Frames

std::shared_ptr<VROTexture> VROARSessioniOS::getCameraBackgroundTexture() {
  return _background;
}

std::unique_ptr<VROARFrame> &VROARSessioniOS::updateFrame() {
  VROARFrameiOS *frameiOS = (VROARFrameiOS *)_currentFrame.get();

  /*
   Update the background image.
   */
  std::vector<std::unique_ptr<VROTextureSubstrate>> substrates =
      _videoTextureCache->createYCbCrTextureSubstrates(frameiOS->getImage());
  _background->setSubstrate(0, std::move(substrates[0]));
  _background->setSubstrate(1, std::move(substrates[1]));

  if (_visionModel) {
    _visionModel->update(frameiOS);
  }

  // Update monocular depth estimator if enabled and either LiDAR is unavailable
  // or monocular depth is explicitly preferred.
  if (_monocularDepthEnabled && _monocularDepthEstimator) {
    if (_preferMonocularDepth || !frameiOS->hasLiDARDepth()) {
      // W4: upload previous frame's pending depth data on the render (GL) thread
      _monocularDepthEstimator->flushPendingDepthUpdate();
      _monocularDepthEstimator->update(frameiOS);
    }
  }

  // Update cloud anchor providers to process pending operations
  {
    ARFrame *arFrame = frameiOS->getARFrame();
    if (arFrame) {
      if (_cloudAnchorProviderARCore != nil) {
        [_cloudAnchorProviderARCore updateWithFrame:arFrame];
      }
      // Improvement 1 + 6B: drive multi-frame host accumulation and resolve
      // localization for the ReactVision provider (no-op when nothing is pending).
      if (_cloudAnchorProviderRV != nil) {
        // The keyframe collector tags the keyframes it captures with the
        // reading in effect, for geo-registration; the heading is the camera's
        // forward bearing, as in AR recordings.
        VROGeospatialPose gps;
        bool compassValid;
        {
          std::lock_guard<std::mutex> lk(_gpsPoseMutex);
          gps = _lastKnownGPSPose;
          compassValid = _hasReceivedHeadingFix;
        }
        double cameraBearing = 0.0;
        bool hasHeading = compassValid &&
            [(VROLocationDelegate *)_rvLocationDelegate cameraForwardBearing:&cameraBearing];
        [_cloudAnchorProviderRV setKeyframeLocationHasGps:gps.isValid()
                                                 latitude:gps.latitude
                                                longitude:gps.longitude
                                               hasHeading:hasHeading
                                                  heading:cameraBearing];
        [_cloudAnchorProviderRV updateWithFrame:arFrame];
      }
#if RVCCA_AVAILABLE
      {
        // Server mode has no map to match per frame, but the fuser's render
        // pose still needs the current sensor pose.
        std::lock_guard<std::mutex> lk(_vpsStateMutex);
        if (_vpsServerMode) {
          _lastVPSCamToWorld    = VROConvert::toMatrix4f(arFrame.camera.transform);
          _lastVPSCamToWorldSet = true;
        }
      }
      // Continuous VPS map localisation: only when rvLoadVPSMap() has a map
      // loaded. updateVPSMapFrame() itself is a cheap no-op without one, but
      // extracting the luma plane and intrinsics below isn't free, so that
      // work is skipped entirely when there's nothing loaded to match against.
      if (_cloudAnchorProviderRV != nil) {
        auto rvProvider = [_cloudAnchorProviderRV cppProvider];
        if (rvProvider && rvProvider->isVPSMapLoaded()) {
          const std::shared_ptr<VROARCamera> &vpsCam = frameiOS->getCamera();
          const uint8_t *vpsLuma = nullptr;
          int vpsLumaW = 0, vpsLumaH = 0;
          float ifx = 0.f, ify = 0.f, icx = 0.f, icy = 0.f;
          // Intrinsics first: they are cheap, and without them the luma copy
          // would be wasted.
          if (vpsCam && vpsCam->getImageIntrinsics(&ifx, &ify, &icx, &icy) &&
              ifx > 1.f && ify > 1.f &&
              frameiOS->getCameraImageY(&vpsLuma, &vpsLumaW, &vpsLumaH) &&
              vpsLuma != nullptr && vpsLumaW > 0 && vpsLumaH > 0) {
            // The sensor pose, as the luma plane and the intrinsics are.
            // getRotation() adds the display orientation's roll
            // (VROARCameraiOS), which in portrait turns every hit about the
            // optical axis, so no two hits agree and the fuser never
            // converges. Android's VROARFrameSnapshot makes the same swap.
            VROMatrix4f vpsCam2World = VROConvert::toMatrix4f(arFrame.camera.transform);
            {
              std::lock_guard<std::mutex> lk(_vpsStateMutex);
              _lastVPSCamToWorld    = vpsCam2World;
              _lastVPSCamToWorldSet = true;
            }

            double nowSec = std::chrono::duration<double>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            std::weak_ptr<VROARSessioniOS> weakSelf = shared_from_this();

            // onHit, if called at all, runs synchronously inside this call (a
            // previous attempt's result being consumed), never on the matching
            // thread. Its transform is the map-to-world transform solved
            // against that attempt's own camera pose.
            rvProvider->updateVPSMapFrame(
                vpsLuma, vpsLumaW, vpsLumaH,
                (double)ifx, (double)ify, (double)icx, (double)icy,
                vpsCam2World,
                [weakSelf, nowSec]
                (const VROMatrix4f &T_world_map, int inlierCount, float reprojRms) {
                  auto strongSelf = weakSelf.lock();
                  if (!strongSelf) return;
                  {
                    std::lock_guard<std::mutex> lk(strongSelf->_vpsStateMutex);
                    strongSelf->_lastVPSHitSet    = true;
                    strongSelf->_lastVPSInliers   = inlierCount;
                    strongSelf->_lastVPSReprojRms = reprojRms;
                  }
                  strongSelf->_vpsLocalizerRV->reportLocalizationHit(T_world_map, nowSec);
                });
          }
        }
      }
#endif
      double iso = currentISO();
      updateCaptureConditions(arFrame, iso);
      maintainTorch();
      if (_recorder && _recorder->getStatus() == VROARRecordingStatus::Recording) {
        // Tag the next pose line with the latest GPS/heading
        // fix, but only when it is genuinely new (timestamp changed) — a
        // location fix arrives far slower than frames, and re-attaching the
        // same one to every frame would misrepresent it as taken "at the
        // instant" of each of them. _lastKnownGPSPose is reused as-is from
        // the ReactVision geospatial path (VROLocationDelegate, started by
        // ensureReactVisionProvider()); nothing here acquires location or
        // heading itself, so this is empty until that provider has been used
        // at least once. The heading is the camera's forward bearing from
        // CoreMotion's true-north attitude, as the recording format specifies,
        // not CLHeading's device heading that geospatial anchors use; its
        // accuracy is CLHeading's, so it needs a valid compass reading too.
        VROGeospatialPose pose;
        bool headingValid;
        {
          std::lock_guard<std::mutex> lk(_gpsPoseMutex);
          pose = _lastKnownGPSPose;
          headingValid = _hasReceivedHeadingFix;
        }
        if (pose.isValid() && pose.timestamp != _lastGpsTimestampPushedToRecorder) {
          _lastGpsTimestampPushedToRecorder = pose.timestamp;
          VROARSessionRecorderIOS::VROARRecordingGeoReading geo;
          geo.hasGps          = true;
          geo.latitude        = pose.latitude;
          geo.longitude       = pose.longitude;
          geo.altitude        = pose.altitude;
          geo.hAccuracy       = pose.horizontalAccuracy;
          double cameraBearing = 0.0;
          geo.hasHeading      = headingValid &&
              [(VROLocationDelegate *)_rvLocationDelegate cameraForwardBearing:&cameraBearing];
          geo.headingDegrees  = cameraBearing;
          geo.headingAccuracyDegrees = pose.headingAccuracy;
          _recorder->setLocationReading(geo);
        }
        _recorder->recordFrame(arFrame, iso);
        if (_recorder->isRecordingStills()) {
          maybeCaptureStill(arFrame);
        }
      }
    }
  }

  return _currentFrame;
}

std::unique_ptr<VROARFrame> &VROARSessioniOS::getLastFrame() {
  return _currentFrame;
}

#pragma mark - Image Targets

void VROARSessioniOS::addARImageTarget(
    std::shared_ptr<VROARImageTarget> target) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  // we'll get a warning for anything but: if(@available(...))
  if (@available(iOS 11.3, *)) {
    // we only support ARKit for now!
    std::shared_ptr<VROARImageTargetiOS> targetiOS =
        std::dynamic_pointer_cast<VROARImageTargetiOS>(target);
    if (targetiOS && getImageTrackingImpl() == VROImageTrackingImpl::ARKit &&
        getTrackingType() == VROTrackingType::DOF6) {
      // init the VROARImageTarget so it creates an ARReferenceImage
      targetiOS->initWithTrackingImpl(VROImageTrackingImpl::ARKit);
      ARReferenceImage *refImage = targetiOS->getARReferenceImage();

      // add the ARReferenceImage and the VROARImageTarget in a map
      _arKitReferenceImageMap[refImage] = target;

      // Add the ARReferenceImage to the set of images for detection, update the
      // config and "run" session. Note, we still need to set the config for the
      // ARSession to start detecting the new target (not just modifying the
      // set). Calling runConfiguration doesn't seem to be necessary in the
      // ARKit 1.5/iOS 11.3 preview, but it doesn't hurt and the "examples" that
      // they have do call it, so let's be safe.
      [_arKitImageDetectionSet addObject:refImage];
      if ([_sessionConfiguration respondsToSelector:@selector(setDetectionImages:)]) {
        ((ARWorldTrackingConfiguration *)_sessionConfiguration).detectionImages =
            _arKitImageDetectionSet;
      }
      rerunIfRunning();
    }
  } else {
    pwarn("[Viro] attempting to use ARKit 1.5 features while not on iOS 11.3+");
    return;
  }
#endif
}

void VROARSessioniOS::removeARImageTarget(
    std::shared_ptr<VROARImageTarget> target) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  // we'll get a warning for anything but: if (@available(...))
  if (@available(iOS 11.3, *)) {
    std::shared_ptr<VROARImageTargetiOS> targetiOS =
        std::dynamic_pointer_cast<VROARImageTargetiOS>(target);
    if (targetiOS && getImageTrackingImpl() == VROImageTrackingImpl::ARKit &&
        getTrackingType() == VROTrackingType::DOF6) {
      ARReferenceImage *refImage = targetiOS->getARReferenceImage();
      if (refImage) {

        // call remove anchor (ARKit should do this IMHO).
        std::shared_ptr<VROARAnchor> anchor = target->getAnchor();
        if (anchor) {
          removeAnchor(anchor);
        }

        // delete the VROARImageTarget from _arKitReferenceImageMap
        for (auto it = _arKitReferenceImageMap.begin();
             it != _arKitReferenceImageMap.end();) {
          if (it->second == target) {
            it = _arKitReferenceImageMap.erase(it);
          } else {
            ++it;
          }
        }

        // delete the ARReferenceImage from the set of images to detect
        [_arKitImageDetectionSet removeObject:refImage];

        if ([_sessionConfiguration respondsToSelector:@selector(setDetectionImages:)]) {
          ((ARWorldTrackingConfiguration *)_sessionConfiguration)
              .detectionImages = _arKitImageDetectionSet;
        }
        rerunIfRunning();
      }
    }
  } else {
    pwarn("[Viro] attempting to use ARKit 1.5 features while not on iOS 11.3+");
    return;
  }
#endif
}

#pragma mark - Object Targets
void VROARSessioniOS::addARObjectTarget(
    std::shared_ptr<VROARObjectTarget> target) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
  if (@available(iOS 12.0, *)) {
    std::shared_ptr<VROARObjectTargetiOS> objectTarget =
        std::dynamic_pointer_cast<VROARObjectTargetiOS>(target);

    if (objectTarget && getTrackingType() == VROTrackingType::DOF6) {
      ARReferenceObject *refObject = objectTarget->getARReferenceObject();
      // A .arobject that failed to load leaves no reference object, and adding
      // nil to the detection set throws.
      if (!refObject) {
        pwarn("[Viro] Skipping object target: its .arobject did not load");
        return;
      }

      // add the ARReferenceObject & VROARObjectTarget to a map
      _arKitReferenceObjectMap[refObject] = target;

      // Add the ARReferenceObject to the set of objects for detection, update
      // the config and "run" session. Note, we still need to set the config for
      // the ARSession to start detecting the new target (not just modifying the
      // set).
      [_arKitObjectDetectionSet addObject:refObject];
      // Only world tracking detects objects; the set waits for it.
      if ([_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
        ((ARWorldTrackingConfiguration *)_sessionConfiguration).detectionObjects =
            _arKitObjectDetectionSet;
        rerunIfRunning();
      }
    }
  }
#endif
}

void VROARSessioniOS::removeARObjectTarget(
    std::shared_ptr<VROARObjectTarget> target) {
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
  if (@available(iOS 12.0, *)) {
    std::shared_ptr<VROARObjectTargetiOS> objectTarget =
        std::dynamic_pointer_cast<VROARObjectTargetiOS>(target);
    if (objectTarget && getTrackingType() == VROTrackingType::DOF6) {
      ARReferenceObject *refObject = objectTarget->getARReferenceObject();
      if (refObject) {

        // call remove anchor (ARKit should do this IMHO).
        std::shared_ptr<VROARAnchor> anchor = target->getAnchor();
        if (anchor) {
          removeAnchor(anchor);
        }

        // delete the VROARImageTarget from _arKitReferenceImageMap
        for (auto it = _arKitReferenceObjectMap.begin();
             it != _arKitReferenceObjectMap.end();) {
          if (it->second == target) {
            it = _arKitReferenceObjectMap.erase(it);
          } else {
            ++it;
          }
        }

        // delete the ARReferenceImage from the set of images to detect
        [_arKitObjectDetectionSet removeObject:refObject];

        if ([_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
          ((ARWorldTrackingConfiguration *)_sessionConfiguration)
              .detectionObjects = _arKitObjectDetectionSet;
          rerunIfRunning();
        }
      }
    }
  }
#endif
}

#pragma mark - Occlusion Support

void VROARSessioniOS::setOcclusionMode(VROOcclusionMode mode) {
    VROARSession::setOcclusionMode(mode);

  bool lidarSupported = false;
  if (@available(iOS 14.0, *)) {
    lidarSupported = [ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticSceneDepth];
  }

    // Scene depth / person segmentation for the new mode, merged with the other depth needs
    updateFrameSemantics();

        // Transparent monocular fallback for depth-based occlusion on non-LiDAR devices
        // Also enable monocular for DepthOnly so hit tests with depth data work on all devices
        if ((mode == VROOcclusionMode::DepthBased || mode == VROOcclusionMode::DepthOnly) && !lidarSupported) {
          NSLog(@"Occlusion mode %s set on non-LiDAR device - auto-enabling monocular depth",
                mode == VROOcclusionMode::DepthOnly ? "DepthOnly" : "DepthBased");
          pinfo("Occlusion mode: Depth requested on non-LiDAR device, auto-enabling monocular depth");
          if (!_monocularDepthEnabled) {
            setMonocularDepthEnabled(true);
          }
        }

        // If user prefers monocular depth, ensure estimator is enabled so we can force mono
        if (mode == VROOcclusionMode::DepthBased && _preferMonocularDepth) {
          NSLog(@"Occlusion mode: User prefers monocular depth over LiDAR");
          pinfo("Occlusion mode: User prefers monocular depth, enabling estimator");
          if (!_monocularDepthEnabled) {
            setMonocularDepthEnabled(true);
          }
        }
}

NSUInteger VROARSessioniOS::computeNeededFrameSemantics() const {
    NSUInteger semantics = 0;
    if (@available(iOS 14.0, *)) {
        ARFrameSemantics needed = ARFrameSemanticNone;
        bool sceneDepthSupported =
            [ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticSceneDepth];
        VROOcclusionMode mode = getOcclusionMode();
        bool depthOcclusion = (mode == VROOcclusionMode::DepthBased || mode == VROOcclusionMode::DepthOnly);

        if ((depthOcclusion || _worldMeshDepthNeeded || isDepthCaptureEnabled()) && sceneDepthSupported) {
            needed |= ARFrameSemanticSceneDepth;
        }
        if (mode == VROOcclusionMode::PeopleOnly) {
            ARFrameSemantics people = needed | ARFrameSemanticPersonSegmentationWithDepth;
            // Not every device can run both: scene depth wins, since recording and the mesh rely on it
            if ([ARWorldTrackingConfiguration supportsFrameSemantics:people]) {
                needed = people;
            }
        }
        semantics = (NSUInteger)needed;
    }
    return semantics;
}

void VROARSessioniOS::updateFrameSemantics() {
    if (@available(iOS 14.0, *)) {
        if ([_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
            ARWorldTrackingConfiguration *config = (ARWorldTrackingConfiguration *)_sessionConfiguration;
            ARFrameSemantics needed = (ARFrameSemantics)computeNeededFrameSemantics();
            if (config.frameSemantics == needed) {
                return;
            }
            config.frameSemantics = needed;
            rerunIfRunning();
        }
    }
}

void VROARSessioniOS::onWorldMeshEnabled(bool enabled) {
    _worldMeshDepthNeeded = enabled;
    updateFrameSemantics();
}

void VROARSessioniOS::setDepthCaptureEnabled(bool enabled) {
    VROARSession::setDepthCaptureEnabled(enabled);
    updateFrameSemantics();
}

bool VROARSessioniOS::isOcclusionSupported() const {
    // Check for LiDAR support first
    if (@available(iOS 14.0, *)) {
        if ([ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticSceneDepth]) {
            return true;
        }
    }

    // Fallback: check for monocular depth estimation support
    if (_monocularDepthEnabled && _monocularDepthEstimator) {
        return _monocularDepthEstimator->isAvailable();
    }

    return false;
}

bool VROARSessioniOS::isOcclusionModeSupported(VROOcclusionMode mode) const {
    if (mode == VROOcclusionMode::Disabled) {
        return true;
    }

    if (@available(iOS 14.0, *)) {
        if (mode == VROOcclusionMode::DepthBased || mode == VROOcclusionMode::DepthOnly) {
      if ([ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticSceneDepth]) {
        return true;
      }

      // Fallback: monocular depth estimation support (model + device)
      if (VROMonocularDepthEstimator::isSupported()) {
        NSBundle *frameworkBundle = [NSBundle bundleForClass:[VROARKitSessionDelegate class]];
        if (!frameworkBundle) {
          frameworkBundle = [NSBundle mainBundle];
        }

        NSString *bundledPath = [frameworkBundle pathForResource:@"DepthPro" ofType:@"mlmodelc"];
        if (!bundledPath) {
          bundledPath = [[NSBundle mainBundle] pathForResource:@"DepthPro" ofType:@"mlmodelc"];
        }

        return bundledPath != nil;
      }
      return false;
        } else if (mode == VROOcclusionMode::PeopleOnly) {
            return [ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticPersonSegmentationWithDepth];
        }
    }
    return false;
}

#pragma mark - Monocular Depth Estimation

void VROARSessioniOS::setMonocularDepthEnabled(bool enabled) {
    _monocularDepthEnabled = enabled;
    NSLog(@"=== Monocular Depth: %s ===", enabled ? "ENABLED" : "DISABLED");
    pinfo("=== Monocular Depth: %s ===", enabled ? "ENABLED" : "DISABLED");
    NSLog(@"Monocular depth %s (loading=%d, estimator=%p)", enabled ? "enabled" : "disabled", _monocularDepthLoading, _monocularDepthEstimator.get());
    pinfo("Monocular depth %s (loading=%s, estimator=%s)",
      enabled ? "enabled" : "disabled",
      _monocularDepthLoading ? "true" : "false",
      _monocularDepthEstimator ? "initialized" : "null");

  if (enabled && !_monocularDepthEstimator && !_monocularDepthLoading) {
    _monocularDepthLoading = true;
    NSLog(@"Starting async DepthPro model load on background queue");
    pinfo("Starting async DepthPro model load on background queue");

    std::weak_ptr<VROARSessioniOS> weakSelf = shared_from_this();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      auto strongSelf = weakSelf.lock();
      if (!strongSelf) {
        return;
      }

      // If monocular depth was disabled while loading, skip initialization
      if (!strongSelf->_monocularDepthEnabled) {
        strongSelf->_monocularDepthLoading = false;
        return;
      }

      // Try framework bundle first (model bundled in ViroKit)
      NSBundle *frameworkBundle = [NSBundle bundleForClass:[VROARKitSessionDelegate class]];

      // Fallback to main app bundle (for custom deployments)
      if (!frameworkBundle) {
        frameworkBundle = [NSBundle mainBundle];
      }

      // Priority order: DAv2 metric indoor > DepthPro > DAv2 relative (needs calibration)
      // DAv2-metric-hypersim gives the best indoor AR accuracy at same speed as DepthPro.
      NSArray<NSString *> *candidates = @[
          @"DepthAnythingV2_metric_indoor",   // DAv2 metric, Hypersim-trained (best indoor)
          @"DepthAnythingV2_metric_outdoor",  // DAv2 metric, KITTI-trained
          @"DepthPro",                         // Apple DepthPro metric
          @"DepthAnythingV2",                  // DAv2 relative (needs _depthScaleFactor calibration)
      ];

      NSString *bundledPath = nil;
      for (NSString *name in candidates) {
          bundledPath = [frameworkBundle pathForResource:name ofType:@"mlmodelc"];
          if (!bundledPath) {
              bundledPath = [[NSBundle mainBundle] pathForResource:name ofType:@"mlmodelc"];
          }
          if (bundledPath) {
              NSLog(@"[ViroDepth] Using depth model: %@ at %@", name, bundledPath);
              break;
          }
      }

      if (bundledPath) {
        strongSelf->initializeMonocularDepthEstimator(bundledPath);
      } else {
        NSLog(@"No depth model found in bundle - tried: %@", [candidates componentsJoinedByString:@", "]);
        pwarn("No monocular depth model found in bundle");
      }

      strongSelf->_monocularDepthLoading = false;
      NSLog(@"Monocular depth model load finished (estimator=%s)", strongSelf->_monocularDepthEstimator ? "initialized" : "failed");
      pinfo("Monocular depth model load finished (estimator=%s)",
          strongSelf->_monocularDepthEstimator ? "initialized" : "failed");
    });
  } else if (!enabled) {
    _monocularDepthLoading = false;
    NSLog(@"Disabling monocular depth, clearing estimator");
    pinfo("Disabling monocular depth, clearing estimator");
    // Disable - clear the estimator to save resources
    if (_monocularDepthEstimator) {
      _monocularDepthEstimator.reset();
    }
    }
}

bool VROARSessioniOS::isMonocularDepthEnabled() const {
    return _monocularDepthEnabled;
}

bool VROARSessioniOS::isMonocularDepthSupported() const {
    if (@available(iOS 14.0, *)) {
        return VROMonocularDepthEstimator::isSupported();
    }
    return false;
}

std::shared_ptr<VROMonocularDepthEstimator> VROARSessioniOS::getMonocularDepthEstimator() const {
    return _monocularDepthEstimator;
}

void VROARSessioniOS::setPreferMonocularDepth(bool prefer) {
    _preferMonocularDepth = prefer;
    NSLog(@"Prefer monocular depth over LiDAR: %s", prefer ? "YES" : "NO");
    pinfo("Prefer monocular depth over LiDAR: %s", prefer ? "YES" : "NO");

  if (prefer && !_monocularDepthEnabled) {
    // If occlusion mode is already DepthBased, we should enable monocular depth now
    // since the user explicitly requested preference for it
    if (getOcclusionMode() == VROOcclusionMode::DepthBased) {
        NSLog(@"[Monocular Depth] Preference set while DepthBased occlusion active - enabling estimator");
        pinfo("Preference set while DepthBased occlusion active, enabling monocular depth");
        setMonocularDepthEnabled(true);
    } else {
        NSLog(@"[Monocular Depth] Preference set but occlusion not DepthBased - waiting to enable");
        pinfo("Preference set but monocular depth not yet enabled (occlusion mode not DepthBased)");
    }
  }
}

bool VROARSessioniOS::isPreferMonocularDepth() const {
    return _preferMonocularDepth;
}

void VROARSessioniOS::setMonocularDepthTargetFPS(int fps) {
    if (_monocularDepthEstimator) {
        _monocularDepthEstimator->setTargetFPS(fps);
        NSLog(@"[ViroDepth] Monocular depth target FPS set to %d", fps);
    }
    _monocularDepthTargetFPS = fps;
}

void VROARSessioniOS::setMonocularDepthScale(float scale) {
    if (_monocularDepthEstimator) {
        _monocularDepthEstimator->setScaleFactor(scale);
        NSLog(@"[ViroDepth] Monocular depth scale set to %.3f", scale);
    }
    // Store so we can apply when the estimator loads later
    _monocularDepthScale = scale;
}

void VROARSessioniOS::initializeMonocularDepthEstimator(NSString *modelPath) {
    NSLog(@"Initializing monocular depth estimator with model: %s", [modelPath UTF8String]);
    pinfo("Initializing monocular depth estimator with model: %s", [modelPath UTF8String]);
    if (!_driver) {
        NSLog(@"ERROR: Cannot initialize depth estimator - no driver available");
        pwarn("Cannot initialize depth estimator - no driver available");
        return;
    }

    _monocularDepthEstimator = std::make_shared<VROMonocularDepthEstimator>(_driver);

    if (!_monocularDepthEstimator->initWithModel(modelPath)) {
        NSLog(@"ERROR: Failed to initialize monocular depth estimator");
        pwarn("Failed to initialize monocular depth estimator");
        _monocularDepthEstimator.reset();
        return;
    }

    if (_monocularDepthScale != 1.0f) {
        _monocularDepthEstimator->setScaleFactor(_monocularDepthScale);
        NSLog(@"[ViroDepth] Applied pending depth scale: %.3f", _monocularDepthScale);
    }
    if (_monocularDepthTargetFPS > 0) {
        _monocularDepthEstimator->setTargetFPS(_monocularDepthTargetFPS);
        NSLog(@"[ViroDepth] Applied pending target FPS: %d", _monocularDepthTargetFPS);
    }

    // Force ANE model specialization now so the first real inference (and thus the
    // first usable depth frame) isn't delayed by many seconds of cold-start compile.
    _monocularDepthEstimator->warmup();

    NSLog(@"SUCCESS: Monocular depth estimator initialized and model loaded successfully");
    pinfo("Monocular depth estimator initialized and model loaded successfully");
}

#pragma mark - Internal Methods

std::shared_ptr<VROARAnchor>
VROARSessioniOS::getAnchorForNative(ARAnchor *anchor) {
  auto kv = _nativeAnchorMap.find(
      std::string([anchor.identifier.UUIDString UTF8String]));
  if (kv != _nativeAnchorMap.end()) {
    return kv->second;
  } else {
    return nullptr;
  }
}

void VROARSessioniOS::setVisionModel(
    std::shared_ptr<VROVisionModel> visionModel) {
  _visionModel = visionModel;
}

void VROARSessioniOS::setFrame(ARFrame *frame) {
  _currentFrame = std::unique_ptr<VROARFrame>(
      new VROARFrameiOS(frame, _viewport, _orientation, shared_from_this()));
}

void VROARSessioniOS::updateAnchorFromNative(
    std::shared_ptr<VROARAnchor> vAnchor, ARAnchor *anchor) {
  if ([anchor isKindOfClass:[ARPlaneAnchor class]]) {
    ARPlaneAnchor *planeAnchor = (ARPlaneAnchor *)anchor;

    std::shared_ptr<VROARPlaneAnchor> pAnchor =
        std::dynamic_pointer_cast<VROARPlaneAnchor>(vAnchor);

    // Get the anchor's world transform
    VROMatrix4f worldTransform = VROConvert::toMatrix4f(anchor.transform);

    // ARKit's planeAnchor.center is the plane center in the anchor's local
    // space To get world coordinates, transform it by the anchor's transform
    VROVector3f localCenter = VROConvert::toVector3f(planeAnchor.center);
    VROVector3f worldCenter = worldTransform.multiply(localCenter);

    // Store center in world coordinates (matching Android/Java API
    // expectations)
    pAnchor->setCenter(worldCenter);

    // Update extent directly from ARKit
    pAnchor->setExtent(VROConvert::toVector3f(planeAnchor.extent));

    // Update alignment
    if (planeAnchor.alignment == ARPlaneAnchorAlignmentHorizontal) {
      pAnchor->setAlignment(VROARPlaneAlignment::Horizontal);
    }
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
    else if (@available(iOS 11.3, *)) {
      if (planeAnchor.alignment == ARPlaneAnchorAlignmentVertical) {
        pAnchor->setAlignment(VROARPlaneAlignment::Vertical);
      }
    }
#endif

    // Update boundary vertices if available
    // ARKit provides boundary vertices in the plane's coordinate space,
    // already relative to the plane center. Use them directly.
    std::vector<VROVector3f> boundaryVertices;
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
    if (@available(iOS 11.3, *)) {
      if (planeAnchor.geometry && planeAnchor.geometry.boundaryVertices &&
          planeAnchor.geometry.boundaryVertexCount > 0) {
        // Reserve space to avoid reallocations
        boundaryVertices.reserve(planeAnchor.geometry.boundaryVertexCount);

        // Apple documentation: "The boundary vertices are in the plane
        // coordinate space" Use them directly - they're already relative to the
        // plane center
        for (int i = 0; i < planeAnchor.geometry.boundaryVertexCount; i++) {
          vector_float3 vertex = planeAnchor.geometry.boundaryVertices[i];
          SCNVector3 vector3 = SCNVector3FromFloat3(vertex);

          // Use ARKit's vertices directly - no transformation needed
          boundaryVertices.push_back(
              VROVector3f(vector3.x, vector3.y, vector3.z));
        }
      }
    }
#endif
    pAnchor->setBoundaryVertices(std::move(boundaryVertices));

    // Extract full mesh geometry (iOS 11.3+)
    // This provides detailed tessellated surface beyond just boundary
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
    if (@available(iOS 11.3, *)) {
      if (planeAnchor.geometry) {
        ARPlaneGeometry *geometry = planeAnchor.geometry;

        // Extract mesh vertices (3D positions)
        std::vector<VROVector3f> meshVertices;
        if (geometry.vertices && geometry.vertexCount > 0) {
          meshVertices.reserve(geometry.vertexCount);
          for (int i = 0; i < geometry.vertexCount; i++) {
            vector_float3 vertex = geometry.vertices[i];
            meshVertices.push_back(VROVector3f(vertex.x, vertex.y, vertex.z));
          }
        }
        pAnchor->setMeshVertices(std::move(meshVertices));

        // Extract texture coordinates
        std::vector<VROVector2f> textureCoordinates;
        if (geometry.textureCoordinates &&
            geometry.textureCoordinateCount > 0) {
          textureCoordinates.reserve(geometry.textureCoordinateCount);
          for (int i = 0; i < geometry.textureCoordinateCount; i++) {
            vector_float2 uv = geometry.textureCoordinates[i];
            textureCoordinates.push_back(VROVector2f(uv.x, uv.y));
          }
        }
        pAnchor->setTextureCoordinates(std::move(textureCoordinates));

        // Extract triangle indices
        std::vector<int> triangleIndices;
        if (geometry.triangleIndices && geometry.triangleCount > 0) {
          triangleIndices.reserve(geometry.triangleCount * 3);
          for (int i = 0; i < geometry.triangleCount * 3; i++) {
            triangleIndices.push_back(geometry.triangleIndices[i]);
          }
        }
        pAnchor->setTriangleIndices(std::move(triangleIndices));
      }
    }
#endif

    // Extract plane classification (iOS 12+)
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
    if (@available(iOS 12.0, *)) {
      VROARPlaneClassification classification = VROARPlaneClassification::None;
      switch (planeAnchor.classification) {
      case ARPlaneClassificationWall:
        classification = VROARPlaneClassification::Wall;
        break;
      case ARPlaneClassificationFloor:
        classification = VROARPlaneClassification::Floor;
        break;
      case ARPlaneClassificationCeiling:
        classification = VROARPlaneClassification::Ceiling;
        break;
      case ARPlaneClassificationTable:
        classification = VROARPlaneClassification::Table;
        break;
      case ARPlaneClassificationSeat:
        classification = VROARPlaneClassification::Seat;
        break;
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 130000
      case ARPlaneClassificationDoor:
        if (@available(iOS 13.0, *)) {
          classification = VROARPlaneClassification::Door;
        }
        break;
      case ARPlaneClassificationWindow:
        if (@available(iOS 13.0, *)) {
          classification = VROARPlaneClassification::Window;
        }
        break;
#endif
      case ARPlaneClassificationNone:
        classification = VROARPlaneClassification::Unknown;
        break;
      default:
        classification = VROARPlaneClassification::Unknown;
        break;
      }
      pAnchor->setClassification(classification);
    }
#endif

    // Record update for diagnostics
    pAnchor->recordUpdate(true);

#ifdef VRO_PLANE_PRECISION_DEBUG_LOGGING
    // PRECISION VALIDATION: Log comparison between ARKit raw data and ViroCore
    // processed data This helps validate that we're preserving native precision
    // WARNING: This logging happens on EVERY plane update and can severely
    // impact performance! Only enable for debugging precision issues.
    VROVector3f arKitLocalCenter = VROConvert::toVector3f(planeAnchor.center);
    VROVector3f arKitExtent = VROConvert::toVector3f(planeAnchor.extent);
    VROVector3f viroWorldCenter = pAnchor->getCenter();
    VROVector3f viroExtent = pAnchor->getExtent();
    VROVector3f transformPosition(worldTransform[12], worldTransform[13],
                                  worldTransform[14]);

    pinfo("ARKit Plane Precision Check:");
    pinfo("  ARKit planeAnchor.center (local): (%.6f, %.6f, %.6f)",
          arKitLocalCenter.x, arKitLocalCenter.y, arKitLocalCenter.z);
    pinfo("  ARKit anchor.transform position: (%.6f, %.6f, %.6f)",
          transformPosition.x, transformPosition.y, transformPosition.z);
    pinfo("  ViroCore center (world): (%.6f, %.6f, %.6f) [should match "
          "transform + local]",
          viroWorldCenter.x, viroWorldCenter.y, viroWorldCenter.z);
    pinfo("  ARKit extent: (%.6f, %.6f, %.6f)", arKitExtent.x, arKitExtent.y,
          arKitExtent.z);
    pinfo("  ViroCore extent: (%.6f, %.6f, %.6f)", viroExtent.x, viroExtent.y,
          viroExtent.z);
    pinfo("  Boundary vertices: %d", (int)boundaryVertices.size());
#endif
  }
  vAnchor->setTransform(VROConvert::toMatrix4f(anchor.transform));
}

void VROARSessioniOS::addAnchor(ARAnchor *anchor) {
  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (!delegate) {
    return;
  }

  std::shared_ptr<VROARAnchor> vAnchor;
  if ([anchor isKindOfClass:[ARPlaneAnchor class]]) {
    vAnchor = std::make_shared<VROARPlaneAnchor>();
  }
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110300
  // Every device from iOS 11.3 takes this branch, so object anchors (iOS 12)
  // must be handled inside it: a sibling `else if (@available(iOS 12.0, *))`
  // is never reached.
  else if (@available(iOS 11.3, *)) {
    if ([anchor isKindOfClass:[ARImageAnchor class]]) {
      ARImageAnchor *imageAnchor = (ARImageAnchor *)anchor;
      auto it = _arKitReferenceImageMap.find(imageAnchor.referenceImage);
      if (it != _arKitReferenceImageMap.end()) {
        std::shared_ptr<VROARImageTarget> target = it->second;
        vAnchor = std::make_shared<VROARImageAnchor>(
            target, VROARImageTrackingMethod::Tracking);
        target->setAnchor(vAnchor);
      }
    }
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 120000
    else if (@available(iOS 12.0, *)) {
      if ([anchor isKindOfClass:[ARObjectAnchor class]]) {
        ARObjectAnchor *objAnchor = (ARObjectAnchor *)anchor;
        auto it = _arKitReferenceObjectMap.find(objAnchor.referenceObject);
        if (it != _arKitReferenceObjectMap.end()) {
          std::shared_ptr<VROARObjectTarget> target = it->second;
          vAnchor = std::make_shared<VROARObjectAnchor>(target);
          target->setAnchor(vAnchor);
        }
      }
    }
#endif
  }
#endif
  else {
    vAnchor = std::make_shared<VROARAnchor>();
  }
  // From iOS 11.3 an anchor of any other class, or an image or object anchor
  // whose target is no longer registered, leaves vAnchor null and is skipped.
  if (!vAnchor) {
    return;
  }
  vAnchor->setId(std::string([anchor.identifier.UUIDString UTF8String]));

  updateAnchorFromNative(vAnchor, anchor);

  addAnchor(vAnchor);
  _nativeAnchorMap[std::string([anchor.identifier.UUIDString UTF8String])] =
      vAnchor;
}

void VROARSessioniOS::updateAnchor(ARAnchor *anchor) {
  auto it = _nativeAnchorMap.find(
      std::string([anchor.identifier.UUIDString UTF8String]));
  if (it != _nativeAnchorMap.end()) {
    std::shared_ptr<VROARAnchor> vAnchor = it->second;

    // ATOMIC UPDATE: Sync anchor data from ARKit and immediately propagate
    // This ensures plane properties and transform are always consistent
    updateAnchorFromNative(vAnchor,
                           anchor); // Updates plane properties + transform
    updateAnchor(it->second);       // Immediately notifies delegates

    // Log diagnostics for plane anchors every 100 updates
    /*
    if ([anchor isKindOfClass:[ARPlaneAnchor class]]) {
      std::shared_ptr<VROARPlaneAnchor> pAnchor =
          std::dynamic_pointer_cast<VROARPlaneAnchor>(vAnchor);
      if (pAnchor && pAnchor->getUpdateCount() % 100 == 0) {
        pinfo("Plane %s: %u updates, extent: %.3f x %.3f, center: (%.3f, %.3f, "
              "%.3f)",
              std::string([anchor.identifier.UUIDString UTF8String]).c_str(),
              pAnchor->getUpdateCount(), pAnchor->getExtent().x,
              pAnchor->getExtent().z, pAnchor->getCenter().x,
              pAnchor->getCenter().y, pAnchor->getCenter().z);
      }
    }
      */
  }
  // else: anchor not in _nativeAnchorMap — normal for ARMeshAnchors, CCA anchors
  // received before ViroReact has processed them. No log needed.
}

void VROARSessioniOS::removeAnchor(ARAnchor *anchor) {
  auto it = _nativeAnchorMap.find(
      std::string([anchor.identifier.UUIDString UTF8String]));
  if (it != _nativeAnchorMap.end()) {
    removeAnchor(it->second);
  }
}

#pragma mark - Geospatial API

void VROARSessioniOS::setGeospatialAnchorProvider(VROGeospatialAnchorProvider provider) {
  VROARSession::setGeospatialAnchorProvider(provider);

  if (provider == VROGeospatialAnchorProvider::ReactVision) {
    // ReactVision has no ARCore/GAR dependency — no VPS, no GAR session config.
    // GPS→AR placement uses createLocalGPSAnchor; backend persistence via createAnchor.
    // _geospatialProviderRV is initialized in setCloudAnchorProvider(ReactVision).
    return;
  }

  // Reset RV provider and stop GPS when switching away
#if RVCCA_AVAILABLE
  if (_rvLocationDelegate) {
    [(VROLocationDelegate *)_rvLocationDelegate stop];
    _rvLocationDelegate = nil;
  }
  _geospatialProviderRV.reset();
#endif

  if (provider == VROGeospatialAnchorProvider::ARCoreGeospatial) {
    // Initialize ARCore provider if not already done (same instance as cloud anchors)
    if (_cloudAnchorProviderARCore == nil) {
      if ([VROCloudAnchorProviderARCore isAvailable]) {
        _cloudAnchorProviderARCore = [[VROCloudAnchorProviderARCore alloc] init];
        if (_cloudAnchorProviderARCore) {
          pinfo("ARCore Geospatial provider initialized successfully");
        } else {
          pwarn("Failed to initialize ARCore Geospatial provider. Check GARAPIKey in Info.plist.");
        }
      } else {
        pwarn("ARCore SDK not available. Add ARCore/Geospatial pod to enable geospatial features.");
      }
    }

    // Defer geospatial mode activation if session is paused (not yet started)
    // This prevents crashes from accessing ARKit session before it's ready
    if (_sessionPaused || _session == nil) {
      pinfo("ARSession not running yet, geospatial mode will be enabled when session starts");
      _needsGeospatialModeApply = true;
    } else {
      // Session is running, enable geospatial mode immediately
      if (_cloudAnchorProviderARCore) {
        [_cloudAnchorProviderARCore setGeospatialModeEnabled:YES];
        pinfo("ARCore Geospatial mode enabled");
      }
    }
  } else {
    // Disable geospatial mode
    if (_cloudAnchorProviderARCore) {
      [_cloudAnchorProviderARCore setGeospatialModeEnabled:NO];
      pinfo("ARCore Geospatial mode disabled");
    }
    _needsGeospatialModeApply = false;
  }
}

bool VROARSessioniOS::isGeospatialModeSupported() const {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    return _geospatialProviderRV != nullptr;
  }
#endif
  if (_cloudAnchorProviderARCore) {
    return [_cloudAnchorProviderARCore isGeospatialModeSupported];
  }
  return [VROCloudAnchorProviderARCore isGeospatialAvailable];
}

void VROARSessioniOS::setGeospatialModeEnabled(bool enabled) {
  if (_cloudAnchorProviderARCore) {
    [_cloudAnchorProviderARCore setGeospatialModeEnabled:enabled];
  }
}

VROEarthTrackingState VROARSessioniOS::getEarthTrackingState() const {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    if (!_geospatialProviderRV) {
      return VROEarthTrackingState::Stopped;
    }
    // WS-D: Enabled requires an actual GPS fix within the accuracy threshold —
    // previously this returned Enabled the instant the provider existed, even
    // with a stale/zero pose, hiding the ~1 min cold-start wait from the app.
    bool accurate = _lastKnownGPSPose.isValid() &&
                    _lastKnownGPSPose.horizontalAccuracy > 0 &&
                    _lastKnownGPSPose.horizontalAccuracy < kVROGeospatialAccuracyThresholdMeters;
    return accurate ? VROEarthTrackingState::Enabled
                    : VROEarthTrackingState::Localizing;
  }
#endif
  if (_cloudAnchorProviderARCore) {
    return [_cloudAnchorProviderARCore getEarthTrackingState];
  }
  return VROEarthTrackingState::Stopped;
}

VROGeospatialPose VROARSessioniOS::getCameraGeospatialPose() const {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    return _lastKnownGPSPose;
  }
#endif
  if (_cloudAnchorProviderARCore) {
    return [_cloudAnchorProviderARCore getCameraGeospatialPose];
  }
  return VROGeospatialPose();
}

bool VROARSessioniOS::isLocationAccuracyReduced() const {
  if (_rvLocationDelegate) {
    return ((VROLocationDelegate *)_rvLocationDelegate).reducedAccuracy;
  }
  return false;
}

void VROARSessioniOS::checkVPSAvailability(double latitude, double longitude,
                                           std::function<void(VROVPSAvailability)> callback) {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    if (callback) callback(_geospatialProviderRV
                           ? VROVPSAvailability::Available
                           : VROVPSAvailability::Unknown);
    return;
  }
#endif
  if (_cloudAnchorProviderARCore) {
    [_cloudAnchorProviderARCore checkVPSAvailability:latitude
                                           longitude:longitude
                                            callback:^(VROVPSAvailability availability) {
      if (callback) {
        callback(availability);
      }
    }];
  } else if (callback) {
    callback(VROVPSAvailability::Unknown);
  }
}

// Create a native ARKit local anchor at the GPS-computed world position.
// AR placement math is delegated to RVCCAGeospatialProvider::computeArPosition()
// (proprietary algorithm inside libreactvisioncca — not exposed in open-source virocore).
#if RVCCA_AVAILABLE
static std::shared_ptr<VROGeospatialAnchor> createLocalGPSAnchor(
    const VROGeospatialPose &devicePose,
    double anchorLat, double anchorLng, double anchorAlt,
    VROGeospatialAnchorType type, VROQuaternion quaternion,
    ReactVisionCCA::RVCCAGeospatialProvider *provider,
    std::string &outError,
    const std::string &knownId = "") {
  if (devicePose.latitude == 0.0 && devicePose.longitude == 0.0) {
    outError = "GPS position not available yet. Ensure location permissions are granted.";
    return nullptr;
  }
  // Compute GPS→AR position. We do NOT call [session addAnchor:] because ARKit cannot
  // refine a GPS-computed position, and doing so triggers didAddAnchors: with a plain
  // ARAnchor subtype that crashes the unrecognized-type dispatch (iOS 12+ SDK).
  auto pos = provider->computeArPosition(
      devicePose.latitude, devicePose.longitude, devicePose.altitude, devicePose.heading,
      anchorLat, anchorLng, anchorAlt);

  simd_quatf q = simd_quaternion(quaternion.X, quaternion.Y, quaternion.Z, quaternion.W);
  simd_float4x4 transform = simd_matrix4x4(q);
  transform.columns[3] = simd_make_float4(pos[0], pos[1], pos[2], 1.0f);

  float m[16];
  m[0]=transform.columns[0].x; m[1]=transform.columns[0].y;
  m[2]=transform.columns[0].z; m[3]=transform.columns[0].w;
  m[4]=transform.columns[1].x; m[5]=transform.columns[1].y;
  m[6]=transform.columns[1].z; m[7]=transform.columns[1].w;
  m[8]=transform.columns[2].x; m[9]=transform.columns[2].y;
  m[10]=transform.columns[2].z;m[11]=transform.columns[2].w;
  m[12]=transform.columns[3].x;m[13]=transform.columns[3].y;
  m[14]=transform.columns[3].z;m[15]=transform.columns[3].w;

  auto geo = std::make_shared<VROGeospatialAnchor>(type, anchorLat, anchorLng, anchorAlt, quaternion);
  std::string anchorId = knownId.empty() ? std::string([[NSUUID UUID].UUIDString UTF8String]) : knownId;
  geo->setId(anchorId);
  geo->setTransform(VROMatrix4f(m));
  geo->setResolveState(VROGeospatialAnchorResolveState::Success);
  return geo;
}
#endif // RVCCA_AVAILABLE

void VROARSessioniOS::createGeospatialAnchor(double latitude, double longitude, double altitude,
                                             VROQuaternion quaternion,
                                             std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                             std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    std::string error;
    auto anchor = createLocalGPSAnchor(_lastKnownGPSPose,
                                       latitude, longitude, altitude,
                                       VROGeospatialAnchorType::WGS84, quaternion,
                                       _geospatialProviderRV.get(), error);
    if (anchor) {
      // Track in _anchors so removeGeospatialAnchor can find and remove it.
      // We push directly (not via addAnchor) to avoid firing anchorWasDetected.
      _anchors.push_back(anchor);
      if (onSuccess) onSuccess(anchor);
    } else {
      if (onFailure) onFailure(error);
    }
    return;
  }
#endif
  if (!_cloudAnchorProviderARCore) {
    if (onFailure) onFailure("Geospatial provider not initialized — set provider='arcore' first.");
    return;
  }

  // Convert VROQuaternion to simd_quatf
  simd_quatf simdQuat = simd_quaternion(quaternion.X, quaternion.Y, quaternion.Z, quaternion.W);

  [_cloudAnchorProviderARCore createGeospatialAnchor:latitude
                                           longitude:longitude
                                            altitude:altitude
                                          quaternion:simdQuat
                                           onSuccess:^(std::shared_ptr<VROGeospatialAnchor> anchor) {
    if (onSuccess) {
      onSuccess(anchor);
    }
  }
                                           onFailure:^(NSString *error) {
    if (onFailure) {
      onFailure(std::string([error UTF8String]));
    }
  }];
}

void VROARSessioniOS::createTerrainAnchor(double latitude, double longitude, double altitudeAboveTerrain,
                                          VROQuaternion quaternion,
                                          std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                          std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    // altitudeAboveTerrain: approximate absolute alt = device altitude + offset
    double absoluteAlt = _lastKnownGPSPose.altitude + altitudeAboveTerrain;
    std::string error;
    auto anchor = createLocalGPSAnchor(_lastKnownGPSPose,
                                       latitude, longitude, absoluteAlt,
                                       VROGeospatialAnchorType::Terrain, quaternion,
                                       _geospatialProviderRV.get(), error);
    if (anchor) { if (onSuccess) onSuccess(anchor); }
    else         { if (onFailure) onFailure(error);  }
    return;
  }
#endif
  if (!_cloudAnchorProviderARCore) {
    if (onFailure) onFailure("Geospatial provider not initialized — set provider='arcore' first.");
    return;
  }

  simd_quatf simdQuat = simd_quaternion(quaternion.X, quaternion.Y, quaternion.Z, quaternion.W);

  [_cloudAnchorProviderARCore createTerrainAnchor:latitude
                                        longitude:longitude
                              altitudeAboveTerrain:altitudeAboveTerrain
                                       quaternion:simdQuat
                                        onSuccess:^(std::shared_ptr<VROGeospatialAnchor> anchor) {
    if (onSuccess) {
      onSuccess(anchor);
    }
  }
                                        onFailure:^(NSString *error) {
    if (onFailure) {
      onFailure(std::string([error UTF8String]));
    }
  }];
}

void VROARSessioniOS::createRooftopAnchor(double latitude, double longitude, double altitudeAboveRooftop,
                                          VROQuaternion quaternion,
                                          std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                          std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    // altitudeAboveRooftop: approximate absolute alt = device altitude + offset
    double absoluteAlt = _lastKnownGPSPose.altitude + altitudeAboveRooftop;
    std::string error;
    auto anchor = createLocalGPSAnchor(_lastKnownGPSPose,
                                       latitude, longitude, absoluteAlt,
                                       VROGeospatialAnchorType::Rooftop, quaternion,
                                       _geospatialProviderRV.get(), error);
    if (anchor) { if (onSuccess) onSuccess(anchor); }
    else         { if (onFailure) onFailure(error);  }
    return;
  }
#endif
  if (!_cloudAnchorProviderARCore) {
    if (onFailure) {
      onFailure("Geospatial provider not initialized. Set geospatialAnchorProvider='arcore-geospatial'.");
    }
    return;
  }

  // Convert VROQuaternion to simd_quatf
  simd_quatf simdQuat = simd_quaternion(quaternion.X, quaternion.Y, quaternion.Z, quaternion.W);

  [_cloudAnchorProviderARCore createRooftopAnchor:latitude
                                        longitude:longitude
                             altitudeAboveRooftop:altitudeAboveRooftop
                                       quaternion:simdQuat
                                        onSuccess:^(std::shared_ptr<VROGeospatialAnchor> anchor) {
    if (onSuccess) {
      onSuccess(anchor);
    }
  }
                                        onFailure:^(NSString *error) {
    if (onFailure) {
      onFailure(std::string([error UTF8String]));
    }
  }];
}

#if RVCCA_AVAILABLE
static std::string rvEscJson(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else out += c;
    }
    return out;
}

static std::string rvGeoAnchorToJson(const ReactVisionCCA::GeospatialAnchorRecord &r) {
    char buf[128];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJson(r.id) + "\",";
    snprintf(buf, sizeof(buf), "%.10f", r.lat); j += "\"lat\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.10f", r.lng); j += "\"lng\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.alt);  j += "\"alt\":"; j += buf; j += ",";
    j += "\"altitudeMode\":\"" + rvEscJson(r.altitudeMode) + "\",";
    j += "\"name\":\"" + rvEscJson(r.name) + "\",";
    j += "\"description\":\"" + rvEscJson(r.description) + "\",";
    j += "\"createdAt\":\"" + rvEscJson(r.createdAt) + "\",";
    j += "\"updatedAt\":\"" + rvEscJson(r.updatedAt) + "\",";
    j += "\"sceneAssetId\":\"" + rvEscJson(r.sceneAssetId) + "\",";
    j += "\"sceneId\":\"" + rvEscJson(r.sceneId) + "\",";
    j += "\"userAssetId\":\"" + rvEscJson(r.userAssetId) + "\",";
    snprintf(buf, sizeof(buf), "%.2f", r.distanceMeters); j += "\"distanceMeters\":"; j += buf;
    // creatorData
    j += ",\"creatorData\":{";
    j += "\"id\":\"" + rvEscJson(r.creatorData.id) + "\",";
    j += "\"firstName\":\"" + rvEscJson(r.creatorData.firstName) + "\",";
    j += "\"lastName\":\"" + rvEscJson(r.creatorData.lastName) + "\"";
    j += "}";
    // sceneAssetData
    if (r.hasSceneAsset) {
        j += ",\"sceneAssetData\":{";
        j += "\"id\":\"" + rvEscJson(r.sceneAssetData.id) + "\",";
        j += "\"name\":\"" + rvEscJson(r.sceneAssetData.name) + "\",";
        j += "\"assetId\":\"" + rvEscJson(r.sceneAssetData.assetId) + "\",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.scale); j += "\"scale\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.positionX); j += "\"positionX\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.positionY); j += "\"positionY\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.positionZ); j += "\"positionZ\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.rotationX); j += "\"rotationX\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.rotationY); j += "\"rotationY\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.rotationZ); j += "\"rotationZ\":"; j += buf;
        j += ",\"teamAsset\":{";
        j += "\"id\":\"" + rvEscJson(r.sceneAssetData.teamAsset.id) + "\",";
        j += "\"name\":\"" + rvEscJson(r.sceneAssetData.teamAsset.name) + "\",";
        j += "\"fileUrl\":\"" + rvEscJson(r.sceneAssetData.teamAsset.fileUrl) + "\",";
        snprintf(buf, sizeof(buf), "%lld", (long long)r.sceneAssetData.teamAsset.fileSize); j += "\"fileSize\":"; j += buf; j += ",";
        j += "\"assetType\":\"" + rvEscJson(r.sceneAssetData.teamAsset.assetType) + "\"";
        j += "}";
        j += "}";
    }
    // sceneData
    if (r.hasScene) {
        j += ",\"sceneData\":{";
        j += "\"id\":\"" + rvEscJson(r.sceneData.id) + "\",";
        j += "\"name\":\"" + rvEscJson(r.sceneData.name) + "\",";
        snprintf(buf, sizeof(buf), "%.10f", r.sceneData.latitude);  j += "\"latitude\":";  j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.10f", r.sceneData.longitude); j += "\"longitude\":"; j += buf; j += ",";
        j += "\"planeDetection\":\"" + rvEscJson(r.sceneData.planeDetection) + "\",";
        j += "\"planeDirection\":\"" + rvEscJson(r.sceneData.planeDirection) + "\",";
        j += "\"createdAt\":\"" + rvEscJson(r.sceneData.createdAt) + "\",";
        j += "\"sceneAssets\":[";
        for (size_t i = 0; i < r.sceneData.sceneAssets.size(); ++i) {
            const auto& sa = r.sceneData.sceneAssets[i];
            if (i > 0) j += ",";
            j += "{";
            j += "\"id\":\"" + rvEscJson(sa.id) + "\",";
            j += "\"name\":\"" + rvEscJson(sa.name) + "\",";
            j += "\"assetId\":\"" + rvEscJson(sa.assetId) + "\",";
            snprintf(buf, sizeof(buf), "%.4f", sa.scale); j += "\"scale\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.positionX); j += "\"positionX\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.positionY); j += "\"positionY\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.positionZ); j += "\"positionZ\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.rotationX); j += "\"rotationX\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.rotationY); j += "\"rotationY\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.rotationZ); j += "\"rotationZ\":"; j += buf;
            j += ",\"teamAsset\":{";
            j += "\"id\":\"" + rvEscJson(sa.teamAsset.id) + "\",";
            j += "\"name\":\"" + rvEscJson(sa.teamAsset.name) + "\",";
            j += "\"fileUrl\":\"" + rvEscJson(sa.teamAsset.fileUrl) + "\",";
            snprintf(buf, sizeof(buf), "%lld", (long long)sa.teamAsset.fileSize); j += "\"fileSize\":"; j += buf; j += ",";
            j += "\"assetType\":\"" + rvEscJson(sa.teamAsset.assetType) + "\"";
            j += "}";
            j += "}";
        }
        j += "]";
        j += "}";
    }
    // userAssetData
    if (r.hasUserAsset) {
        j += ",\"userAssetData\":{";
        j += "\"id\":\"" + rvEscJson(r.userAssetData.id) + "\",";
        j += "\"name\":\"" + rvEscJson(r.userAssetData.name) + "\",";
        j += "\"description\":\"" + rvEscJson(r.userAssetData.description) + "\",";
        j += "\"fileUrl\":\"" + rvEscJson(r.userAssetData.fileUrl) + "\",";
        snprintf(buf, sizeof(buf), "%lld", (long long)r.userAssetData.fileSize); j += "\"fileSize\":"; j += buf; j += ",";
        j += "\"assetType\":\"" + rvEscJson(r.userAssetData.assetType) + "\",";
        j += "\"externalUserId\":\"" + rvEscJson(r.userAssetData.externalUserId) + "\",";
        j += "\"moderationStatus\":\"" + rvEscJson(r.userAssetData.moderationStatus) + "\",";
        j += "\"createdAt\":\"" + rvEscJson(r.userAssetData.createdAt) + "\"";
        j += "}";
    }
    j += "}";
    return j;
}
#endif // RVCCA_AVAILABLE

void VROARSessioniOS::removeGeospatialAnchor(std::shared_ptr<VROGeospatialAnchor> anchor) {
  if (!anchor) return;
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    // Remove from local _anchors by ID. Pointer equality is unreliable here because
    // the caller may reconstruct a dummy anchor from the stored ID.
    // Do NOT call _geospatialProviderRV->deleteAnchor() — that hits the backend DELETE.
    // Use rvDeleteGeospatialAnchor() for explicit backend deletion.
    const std::string targetId = anchor->getId();
    _anchors.erase(
        std::remove_if(_anchors.begin(), _anchors.end(),
                       [&targetId](const std::shared_ptr<VROARAnchor> &a) {
                         return a->getId() == targetId;
                       }),
        _anchors.end());
    return;
  }
#endif
  if (_cloudAnchorProviderARCore) {
    NSString *anchorId = [NSString stringWithUTF8String:anchor->getId().c_str()];
    [_cloudAnchorProviderARCore removeGeospatialAnchor:anchorId];
  }
}

void VROARSessioniOS::resolveGeospatialAnchor(const std::string& platformUuid,
                                               VROQuaternion quaternion,
                                               std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                               std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
  if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
    if (!_geospatialProviderRV) {
      if (onFailure) onFailure("ReactVision geospatial provider not initialized");
      return;
    }
    if (_lastKnownGPSPose.latitude == 0.0 && _lastKnownGPSPose.longitude == 0.0) {
      if (onFailure) onFailure("GPS position not available yet. Ensure location permissions are granted.");
      return;
    }
    VROGeospatialPose devicePose = _lastKnownGPSPose;
    _geospatialProviderRV->getAnchor(platformUuid,
        [this, devicePose, platformUuid, quaternion, onSuccess, onFailure]
        (ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialAnchorRecord> r) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (!r.success) {
              if (onFailure) onFailure(r.error.message);
              return;
            }
            std::string error;
            auto anchor = createLocalGPSAnchor(devicePose,
                                               r.data.lat, r.data.lng, r.data.alt,
                                               VROGeospatialAnchorType::WGS84, quaternion,
                                               _geospatialProviderRV.get(), error, platformUuid);
            if (anchor) {
              // Track in _anchors so removeGeospatialAnchor can find and remove it.
              // Push directly (not via addAnchor) to avoid firing anchorWasDetected.
              this->_anchors.push_back(anchor);
              if (onSuccess) onSuccess(anchor);
            } else {
              if (onFailure) onFailure(error);
            }
          });
        });
    return;
  }
#endif
  if (onFailure) onFailure("resolveGeospatialAnchor requires ReactVision geospatial provider");
}

void VROARSessioniOS::hostGeospatialAnchor(double latitude, double longitude, double altitude,
                                            const std::string& altitudeMode,
                                            std::function<void(std::string)> onSuccess,
                                            std::function<void(std::string)> onFailure) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    ReactVisionCCA::GeospatialCreateRequest req;
    req.lat = latitude;
    req.lng = longitude;
    req.alt = altitude;
    req.altitudeMode = altitudeMode.empty() ? "street_level" : altitudeMode;
    _geospatialProviderRV->createAnchor(req,
        [onSuccess, onFailure](ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialAnchorRecord> r) {
          if (r.success) { if (onSuccess) onSuccess(r.data.id); }
          else           { if (onFailure) onFailure(r.error.message); }
        });
    return;
  }
#endif
  if (onFailure) onFailure("hostGeospatialAnchor requires ReactVision geospatial provider");
}

void VROARSessioniOS::rvGetGeospatialAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    _geospatialProviderRV->getAnchor(anchorId,
        [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialAnchorRecord> r) {
      if (callback) {
        if (r.success) callback(true, rvGeoAnchorToJson(r.data), "");
        else            callback(false, "", r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", "ReactVision geospatial provider not available");
}

void VROARSessioniOS::rvFindNearbyGeospatialAnchors(
    double lat, double lng, double radius, int limit,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    _geospatialProviderRV->findNearby(lat, lng, radius, limit,
        [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::GeospatialAnchorRecord>> r) {
      if (callback) {
        if (r.success) {
          std::string json = "[";
          for (size_t i = 0; i < r.data.size(); ++i) {
            if (i > 0) json += ",";
            json += rvGeoAnchorToJson(r.data[i]);
          }
          json += "]";
          callback(true, json, "");
        } else {
          callback(false, "", r.error.message);
        }
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", "ReactVision geospatial provider not available");
}

void VROARSessioniOS::rvUpdateGeospatialAnchor(
    const std::string& anchorId,
    const std::string& sceneAssetId,
    const std::string& sceneId,
    const std::string& name,
    const std::string& userAssetId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    ReactVisionCCA::GeospatialUpdateRequest req;
    if (!sceneAssetId.empty()) req.sceneAssetId = sceneAssetId;
    if (!sceneId.empty())      req.sceneId      = sceneId;
    if (!name.empty())         req.name         = name;
    if (!userAssetId.empty())  req.userAssetId  = userAssetId;
    _geospatialProviderRV->updateAnchor(anchorId, req,
        [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialAnchorRecord> r) {
      if (callback) {
        if (r.success) callback(true, rvGeoAnchorToJson(r.data), "");
        else            callback(false, "", r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", "ReactVision geospatial provider not available");
}

void VROARSessioniOS::rvUploadAsset(
    const std::string& filePath,
    const std::string& assetType,
    const std::string& fileName,
    const std::string& appUserId,
    std::function<void(bool, std::string, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    // Read file bytes from local URI/path
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:filePath.c_str()]];
    if (!url) url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:filePath.c_str()]];
    NSData *nsData = [NSData dataWithContentsOfURL:url];
    if (!nsData) {
      if (callback) callback(false, "", "", "Failed to read file at path: " + filePath);
      return;
    }
    std::vector<uint8_t> bytes((const uint8_t*)nsData.bytes,
                               (const uint8_t*)nsData.bytes + nsData.length);
    _geospatialProviderRV->uploadAsset(assetType, fileName, bytes, appUserId,
        [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::AssetUploadResult> r) {
      if (callback) {
        if (r.success) callback(true, r.data.id, r.data.url.empty() ? r.data.fileUrl : r.data.url, "");
        else            callback(false, "", "", r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", "", "ReactVision geospatial provider not available");
}

void VROARSessioniOS::rvDeleteGeospatialAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string)> callback) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    _geospatialProviderRV->deleteAnchor(anchorId,
        [callback](bool success, ReactVisionCCA::ApiError err) {
      if (callback) {
        callback(success, success ? "" : err.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "ReactVision geospatial provider not available");
}

void VROARSessioniOS::rvListGeospatialAnchors(
    int limit, int offset,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
  if (_geospatialProviderRV) {
    _geospatialProviderRV->listAnchors(limit, offset,
        [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialListResult> r) {
      if (callback) {
        if (r.success) {
          std::string json = "[";
          const auto& anchors = r.data.anchors;
          for (size_t i = 0; i < anchors.size(); ++i) {
            if (i > 0) json += ",";
            json += rvGeoAnchorToJson(anchors[i]);
          }
          json += "]";
          callback(true, json, "");
        } else {
          callback(false, "", r.error.message);
        }
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", "ReactVision geospatial provider not available");
}

// ── Cloud anchor management ───────────────────────────────────────────────────

#if RVCCA_AVAILABLE

static std::string rvSceneAssetToJson(const ReactVisionCCA::SceneAPIAsset& a) {
    char buf[256];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJson(a.id) + "\",";
    j += "\"name\":\"" + rvEscJson(a.name) + "\",";
    j += "\"description\":\"" + rvEscJson(a.description) + "\",";
    j += "\"fileUrl\":\"" + rvEscJson(a.fileUrl) + "\",";
    j += "\"fileSize\":" + std::to_string(a.fileSize) + ",";
    j += "\"assetTypeName\":\"" + rvEscJson(a.assetTypeName) + "\",";
    snprintf(buf, sizeof(buf), "%.6f", a.positionX); j += "\"positionX\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.positionY); j += "\"positionY\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.positionZ); j += "\"positionZ\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationX); j += "\"rotationX\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationY); j += "\"rotationY\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationZ); j += "\"rotationZ\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.scale);     j += "\"scale\":";     j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.10f", a.latitude);  j += "\"latitude\":";  j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.10f", a.longitude); j += "\"longitude\":"; j += buf; j += ",";
    j += std::string("\"isDraggable\":") + (a.isDraggable ? "true" : "false") + ",";
    j += "\"triggerImageUrl\":\"" + rvEscJson(a.triggerImageUrl) + "\",";
    j += "\"triggerImageOrientation\":\"" + rvEscJson(a.triggerImageOrientation) + "\",";
    snprintf(buf, sizeof(buf), "%.6f", a.triggerImagePhysicalWidthM);
    j += "\"triggerImagePhysicalWidthM\":"; j += buf; j += ",";
    j += "\"createdAt\":\"" + rvEscJson(a.createdAt) + "\",";
    j += "\"updatedAt\":\"" + rvEscJson(a.updatedAt) + "\"";
    j += "}";
    return j;
}

static std::string rvCloudAssetToJson(const ReactVisionCCA::CloudAnchorAsset& a) {
    char buf[256];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJson(a.id) + "\",";
    j += "\"name\":\"" + rvEscJson(a.name) + "\",";
    j += "\"fileUrl\":\"" + rvEscJson(a.fileUrl) + "\",";
    j += "\"assetType\":\"" + rvEscJson(a.assetType) + "\",";
    snprintf(buf, sizeof(buf), "%.6f", a.positionX); j += "\"positionX\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.positionY); j += "\"positionY\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.positionZ); j += "\"positionZ\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationX); j += "\"rotationX\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationY); j += "\"rotationY\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationZ); j += "\"rotationZ\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.rotationW); j += "\"rotationW\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.6f", a.scale);     j += "\"scale\":";     j += buf; j += ",";
    j += std::string("\"isVisible\":") + (a.isVisible ? "true" : "false");
    j += "}";
    return j;
}

// WS-C: serializes a VROMatrix4f as 16 comma-separated floats (column-major,
// matching getArray()) so it can cross the RN bridge as an opaque string —
// see VROARSession::rvFinishScan().
static std::string rvMatrixToCsv(const VROMatrix4f& m) {
    const float* a = m.getArray();
    std::string csv;
    char buf[32];
    for (int i = 0; i < 16; ++i) {
        snprintf(buf, sizeof(buf), i == 0 ? "%g" : ",%g", a[i]);
        csv += buf;
    }
    return csv;
}

static std::string rvCloudAnchorToJson(const ReactVisionCCA::CloudAnchorRecord& r) {
    char buf[128];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJson(r.id) + "\",";
    j += "\"projectId\":\"" + rvEscJson(r.projectId) + "\",";
    j += "\"name\":\"" + rvEscJson(r.name) + "\",";
    j += "\"description\":\"" + rvEscJson(r.description) + "\",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraFx); j += "\"cameraFx\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraFy); j += "\"cameraFy\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraCx); j += "\"cameraCx\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraCy); j += "\"cameraCy\":"; j += buf; j += ",";
    j += "\"imageWidth\":" + std::to_string(r.imageWidth) + ",";
    j += "\"imageHeight\":" + std::to_string(r.imageHeight) + ",";
    j += "\"descriptorsUrl\":\"" + rvEscJson(r.descriptorsUrl) + "\",";
    j += "\"descriptorCount\":" + std::to_string(r.descriptorCount) + ",";
    j += "\"keypointCount\":" + std::to_string(r.keypointCount) + ",";
    snprintf(buf, sizeof(buf), "%.10f", r.latitude);  j += "\"latitude\":";  j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.10f", r.longitude); j += "\"longitude\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f",  r.altitude);  j += "\"altitude\":";  j += buf; j += ",";
    j += "\"platform\":\"" + rvEscJson(r.platform) + "\",";
    j += "\"deviceModel\":\"" + rvEscJson(r.deviceModel) + "\",";
    j += "\"externalUserId\":\"" + rvEscJson(r.externalUserId) + "\",";
    j += std::string("\"isPublic\":") + (r.isPublic ? "true" : "false") + ",";
    j += "\"resolveCount\":" + std::to_string(r.resolveCount) + ",";
    j += "\"successfulResolveCount\":" + std::to_string(r.successfulResolveCount) + ",";
    snprintf(buf, sizeof(buf), "%.4f", r.averageConfidence); j += "\"averageConfidence\":"; j += buf; j += ",";
    j += "\"lastResolvedAt\":\"" + rvEscJson(r.lastResolvedAt) + "\",";
    j += "\"createdAt\":\"" + rvEscJson(r.createdAt) + "\",";
    // tags array
    j += "\"tags\":[";
    for (size_t i = 0; i < r.tags.size(); ++i) {
        if (i > 0) j += ",";
        j += "\"" + rvEscJson(r.tags[i]) + "\"";
    }
    j += "],";
    // assets array
    j += "\"assets\":[";
    for (size_t i = 0; i < r.assets.size(); ++i) {
        if (i > 0) j += ",";
        j += rvCloudAssetToJson(r.assets[i]);
    }
    j += "]}";
    return j;
}
#endif // RVCCA_AVAILABLE

void VROARSessioniOS::rvCancelOperations() {
#if RVCCA_AVAILABLE
  // Never creates the provider: with none there is nothing to cancel.
  if (_cloudAnchorProviderRV) {
    auto p = [_cloudAnchorProviderRV cppProvider];
    if (p) {
      p->cancelAllOperations();
      p->cancelScan();
    }
  }
#endif
}

void VROARSessioniOS::rvStartScan() {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->startScan();
    return;
  }
#endif
  // Said out loud rather than returned silently. startScan() has no callback, so a missing
  // provider used to be indistinguishable from a scan that started — the app would only find out
  // at finishScan(), a walk around the room later.
#if !RVCCA_AVAILABLE
  rvError = "ReactVisionCCA library not linked";
#endif
  pwarn("rvStartScan: %s. Set RVApiKey and RVProjectId in Info.plist or a session, and "
        "provider=\"reactvision\" on the navigator. Nothing was scanned.", rvError.c_str());
}

std::string VROARSessioniOS::rvGetScanStatusJson() {
#if RVCCA_AVAILABLE
  auto p = [_cloudAnchorProviderRV cppProvider];
  if (p) {
    auto st = p->getScanStatus();
    std::ostringstream os;
    os << "{\"available\":true"
       << ",\"scanning\":"            << (st.scanning ? "true" : "false")
       << ",\"keyframes\":"           << st.keyframes
       << ",\"viewpointPairs\":"      << st.viewpointPairs
       << ",\"cameraSpreadMeters\":"  << st.cameraSpreadMeters
       << ",\"minKeyframes\":"        << st.minKeyframes
       << ",\"minViewpointPairs\":"   << st.minViewpointPairs
       << ",\"minSpreadMeters\":"     << st.minSpreadMeters
       << ",\"meetsKeyframes\":"      << (st.meetsKeyframes ? "true" : "false")
       << ",\"meetsViewpointPairs\":" << (st.meetsViewpointPairs ? "true" : "false")
       << ",\"meetsSpread\":"         << (st.meetsSpread ? "true" : "false")
       << ",\"triangulatedPoints\":"  << st.triangulatedPoints
       << ",\"minTriangulatedPoints\":" << st.minTriangulatedPoints
       << "}";
    return os.str();
  }
#endif
  return "{\"available\":false}";
}

std::string VROARSessioniOS::rvGetScanDiagnosticsJson() {
#if RVCCA_AVAILABLE
  auto p = [_cloudAnchorProviderRV cppProvider];
  if (p) {
    auto d = p->getLastScanDiagnostics();
    std::ostringstream os;
    os << "{\"valid\":"               << (d.valid ? "true" : "false")
       << ",\"keyframes\":"           << d.keyframes
       << ",\"triangulatedPoints\":"  << d.triangulatedPoints
       << ",\"viewpointPairs\":"      << d.viewpointPairs
       << ",\"spreadMeters\":"        << d.spreadMeters
       << ",\"minPoints\":"           << d.minPoints
       << ",\"minViewpointPairs\":"   << d.minViewpointPairs
       << ",\"minSpreadMeters\":"     << d.minSpreadMeters
       << ",\"storedFeatures\":"      << d.storedFeatures
       << ",\"minStoredFeatures\":"   << d.minStoredFeatures
       << ",\"recommendedStoredFeatures\":" << d.recommendedStoredFeatures
       << "}";
    return os.str();
  }
#endif
  return "{\"valid\":false}";
}

void VROARSessioniOS::rvFinishScan(
    int ttlDays,
    std::function<void(bool, std::string, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->finishScan(ttlDays,
        [callback](const std::string& cloudAnchorId, const VROMatrix4f& locationTransform) {
          if (callback) callback(true, cloudAnchorId, rvMatrixToCsv(locationTransform), "");
        },
        [callback](const std::string& error, ReactVisionCCA::RVCCACloudAnchorProvider::ErrorCode) {
          if (callback) callback(false, "", "", error);
        });
    return;
  }
#endif
  if (callback) callback(false, "", "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

// ── Continuous VPS map localisation ─────────────────────────────────────────

bool VROARSessioniOS::rvLoadVPSMap(const std::string& rvmapBytes) {
#if RVCCA_AVAILABLE
  std::string rvError;
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    bool ok = p->loadVPSMap(rvmapBytes);
    if (ok) {
      _vpsLocalizerRV->reset();
      std::lock_guard<std::mutex> lk(_vpsStateMutex);
      _vpsServerMode = false;
      _lastVPSCamToWorldSet = false;
      _lastVPSHitSet = false;
    }
    return ok;
  }
#endif
  return false;
}

void VROARSessioniOS::rvUnloadVPSMap() {
#if RVCCA_AVAILABLE
  if (_cloudAnchorProviderRV) {
    auto p = [_cloudAnchorProviderRV cppProvider];
    if (p) p->unloadVPSMap();
  }
  _vpsLocalizerRV->reset();
  std::lock_guard<std::mutex> lk(_vpsStateMutex);
  _vpsServerMode = false;   // unloading ends a server-mode session too
  _lastVPSCamToWorldSet = false;
  _lastVPSHitSet = false;
#endif
}

bool VROARSessioniOS::rvIsVPSMapLoaded() {
#if RVCCA_AVAILABLE
  if (_cloudAnchorProviderRV) {
    auto p = [_cloudAnchorProviderRV cppProvider];
    if (p) return p->isVPSMapLoaded();
  }
#endif
  return false;
}

bool VROARSessioniOS::rvStartVPSServerSession() {
#if RVCCA_AVAILABLE
  if (_cloudAnchorProviderRV) {
    auto p = [_cloudAnchorProviderRV cppProvider];
    if (p) p->unloadVPSMap();
  }
  _vpsLocalizerRV->reset();
  std::lock_guard<std::mutex> lk(_vpsStateMutex);
  _vpsServerMode = true;
  _lastVPSCamToWorldSet = false;
  _lastVPSHitSet = false;
  return true;
#else
  return false;
#endif
}

void VROARSessioniOS::rvStopVPSServerSession() {
#if RVCCA_AVAILABLE
  _vpsLocalizerRV->reset();
  std::lock_guard<std::mutex> lk(_vpsStateMutex);
  _vpsServerMode = false;
  _lastVPSCamToWorldSet = false;
  _lastVPSHitSet = false;
#endif
}

bool VROARSessioniOS::rvReportVPSServerFix(const VROMatrix4f &T_world_cam, const VROMatrix4f &T_map_cam,
                                           int inliers) {
#if RVCCA_AVAILABLE
  {
    std::lock_guard<std::mutex> lk(_vpsStateMutex);
    if (!_vpsServerMode) return false;
    _lastVPSHitSet    = true;
    _lastVPSInliers   = inliers;
    _lastVPSReprojRms = 0.f;   // the backend reports inliers, not a reprojection error
  }
  double nowSec = std::chrono::duration<double>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  _vpsLocalizerRV->reportLocalizationHit(vpsServerFixToWorldMap(T_world_cam, T_map_cam), nowSec);
  return true;
#else
  return false;
#endif
}

bool VROARSessioniOS::rvGetVPSWorldFromMap(VROMatrix4f &T_world_map) const {
#if RVCCA_AVAILABLE
  if (_vpsLocalizerRV->isConverged()) {
    T_world_map = _vpsLocalizerRV->getSmoothedTMapWorld().invert();
    return true;
  }
#endif
  return false;
}

std::string VROARSessioniOS::rvGetVPSLocalizationJson() {
#if RVCCA_AVAILABLE
  std::shared_ptr<ReactVisionCCA::RVCCACloudAnchorProvider> p;
  if (_cloudAnchorProviderRV) {
    p = [_cloudAnchorProviderRV cppProvider];
  }
  bool serverMode;
  {
    std::lock_guard<std::mutex> lk(_vpsStateMutex);
    serverMode = _vpsServerMode;
  }
  {
    if (p || serverMode) {
      bool loaded = serverMode || (p && p->isVPSMapLoaded());
      bool converged = _vpsLocalizerRV->isConverged();
      bool hitSet, camSet;
      int inliers;
      float rms;
      VROMatrix4f cam;
      {
        std::lock_guard<std::mutex> lk(_vpsStateMutex);
        hitSet = _lastVPSHitSet;   inliers = _lastVPSInliers; rms = _lastVPSReprojRms;
        camSet = _lastVPSCamToWorldSet; cam = _lastVPSCamToWorld;
      }
      std::ostringstream os;
      os << "{\"available\":true"
         << ",\"loaded\":" << (loaded ? "true" : "false")
         << ",\"mode\":\"" << (serverMode ? "server" : "device") << "\""
         << ",\"converged\":" << (converged ? "true" : "false");
      if (hitSet && std::isfinite(rms)) {
        os << ",\"lastHitInliers\":" << inliers
           << ",\"lastHitReprojRms\":" << rms;
      }
      if (converged && camSet) {
        VROMatrix4f renderPose = _vpsLocalizerRV->getRenderPose(cam);
        os << ",\"renderPose\":\"" << rvMatrixToCsv(renderPose) << "\"";
      }
      VROMatrix4f worldFromMap;
      if (converged && rvGetVPSWorldFromMap(worldFromMap)) {
        os << ",\"worldFromMap\":\"" << rvMatrixToCsv(worldFromMap) << "\"";
      }
      os << "}";
      return os.str();
    }
  }
#endif
  return "{\"available\":false}";
}

void VROARSessioniOS::rvGetCloudAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->getCloudAnchor(anchorId,
        [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::CloudAnchorRecord> r) {
      if (callback) {
        if (r.success) callback(true, rvCloudAnchorToJson(r.data), "");
        else            callback(false, "", r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvListCloudAnchors(
    int limit, int offset,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->listCloudAnchors(limit, offset,
        [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::CloudAnchorRecord>> r) {
      if (callback) {
        if (r.success) {
          std::string json = "[";
          for (size_t i = 0; i < r.data.size(); ++i) {
            if (i > 0) json += ",";
            json += rvCloudAnchorToJson(r.data[i]);
          }
          json += "]";
          callback(true, json, "");
        } else {
          callback(false, "", r.error.message);
        }
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvUpdateCloudAnchor(
    const std::string& anchorId,
    const std::string& name,
    const std::string& description,
    bool isPublic,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->updateCloudAnchor(anchorId, name, description, isPublic,
        [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::CloudAnchorRecord> r) {
      if (callback) {
        if (r.success) callback(true, rvCloudAnchorToJson(r.data), "");
        else            callback(false, "", r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvDeleteCloudAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->deleteCloudAnchor(anchorId,
        [callback](bool success, ReactVisionCCA::ApiError err) {
      if (callback) callback(success, success ? "" : err.message);
    });
    return;
  }
#endif
  if (callback) callback(false, rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvFindNearbyCloudAnchors(
    double lat, double lng, double radius, int limit,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->findNearbyCloudAnchors(lat, lng, radius, limit,
        [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::CloudAnchorRecord>> r) {
      if (callback) {
        if (r.success) {
          std::string json = "[";
          for (size_t i = 0; i < r.data.size(); ++i) {
            if (i > 0) json += ",";
            json += rvCloudAnchorToJson(r.data[i]);
          }
          json += "]";
          callback(true, json, "");
        } else {
          callback(false, "", r.error.message);
        }
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvAttachAssetToCloudAnchor(
    const std::string& anchorId,
    const std::string& fileUrl,
    int64_t fileSize,
    const std::string& name,
    const std::string& assetType,
    const std::string& externalUserId,
    std::function<void(bool, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->attachAssetToCloudAnchor(anchorId, fileUrl, fileSize, name, assetType, externalUserId,
        [callback](bool success, ReactVisionCCA::ApiError err) {
      if (callback) callback(success, success ? "" : err.message);
    });
    return;
  }
#endif
  if (callback) callback(false, rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvRemoveAssetFromCloudAnchor(
    const std::string& anchorId,
    const std::string& assetId,
    std::function<void(bool, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->removeAssetFromCloudAnchor(anchorId, assetId,
        [callback](bool success, ReactVisionCCA::ApiError err) {
      if (callback) callback(success, success ? "" : err.message);
    });
    return;
  }
#endif
  if (callback) callback(false, rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvTrackCloudAnchorResolution(
    const std::string& anchorId,
    bool success,
    double confidence,
    int matchCount,
    int inlierCount,
    int processingTimeMs,
    const std::string& platform,
    const std::string& externalUserId,
    std::function<void(bool, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->trackResolution(anchorId, success, confidence, matchCount, inlierCount,
        processingTimeMs, platform, externalUserId,
        [callback](bool ok, ReactVisionCCA::ApiError err) {
      if (callback) callback(ok, ok ? "" : err.message);
    });
    return;
  }
#endif
  if (callback) callback(false, rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvGetProject(
    const std::string& projectId,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->getProject(projectId,
        [callback](ReactVisionCCA::ApiResult<std::string> r) {
      if (callback) {
        callback(r.success, r.data, r.success ? "" : r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvGetScene(
    const std::string& sceneId,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->getScene(sceneId,
        [callback](ReactVisionCCA::ApiResult<std::string> r) {
      if (callback) {
        callback(r.success, r.data, r.success ? "" : r.error.message);
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

void VROARSessioniOS::rvGetSceneAssets(
    const std::string& sceneId,
    std::function<void(bool, std::string, std::string)> callback) {
  std::string rvError;
#if RVCCA_AVAILABLE
  auto p = [ensureReactVisionProvider(rvError) cppProvider];
  if (p) {
    p->getSceneAssets(sceneId,
        [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::SceneAPIAsset>> r) {
      if (callback) {
        if (r.success) {
          std::string json = "[";
          for (size_t i = 0; i < r.data.size(); ++i) {
            if (i > 0) json += ",";
            json += rvSceneAssetToJson(r.data[i]);
          }
          json += "]";
          callback(true, json, "");
        } else {
          callback(false, "", r.error.message);
        }
      }
    });
    return;
  }
#endif
  if (callback) callback(false, "", rvError.empty() ? "ReactVision cloud anchor provider not available" : rvError);
}

#pragma mark - Scene Semantics API

bool VROARSessioniOS::isSemanticModeSupported() const {
  // Scene Semantics on iOS requires ARCore SDK with Semantics extension
  // Initialize the provider if needed to check support
  if (_cloudAnchorProviderARCore == nil) {
    // Try to create provider temporarily to check support
    // Note: This is a const method, so we need a mutable cast
    VROARSessioniOS *mutableSelf = const_cast<VROARSessioniOS *>(this);
    mutableSelf->_cloudAnchorProviderARCore = [[VROCloudAnchorProviderARCore alloc] init];
    if (mutableSelf->_cloudAnchorProviderARCore) {
      pinfo("ARCore provider initialized for Scene Semantics support check");
    }
  }

  if (_cloudAnchorProviderARCore != nil) {
    return [_cloudAnchorProviderARCore isSemanticModeSupported];
  }
  return false;
}

void VROARSessioniOS::setSemanticModeEnabled(bool enabled) {
  _semanticModeEnabled = enabled;

  // Initialize ARCore provider if needed for semantics
  if (_cloudAnchorProviderARCore == nil && enabled) {
    _cloudAnchorProviderARCore = [[VROCloudAnchorProviderARCore alloc] init];
    if (_cloudAnchorProviderARCore) {
      pinfo("ARCore provider initialized for Scene Semantics");
    } else {
      pwarn("⚠️ Failed to initialize ARCore provider for Scene Semantics");
      pwarn("⚠️ Make sure GARAPIKey is set in Info.plist");
      _semanticModeEnabled = false;
      return;
    }
  }

  if (_cloudAnchorProviderARCore != nil) {
    // Check if semantic mode is supported before enabling
    if (enabled && !isSemanticModeSupported()) {
      pwarn("⚠️ Scene Semantics is not supported on this device, ignoring setSemanticModeEnabled(true)");
      _semanticModeEnabled = false;
      return;
    }

    [_cloudAnchorProviderARCore setSemanticModeEnabled:enabled];
    pinfo("Scene Semantics mode set to %s", enabled ? "ENABLED" : "DISABLED");
  } else if (enabled) {
    pwarn("⚠️ Scene Semantics requires ARCore SDK. Add ARCore/Semantics pod to your Podfile.");
    _semanticModeEnabled = false;
  }
}

float VROARSessioniOS::getSemanticLabelFraction(VROSemanticLabel label) const {
  if (_cloudAnchorProviderARCore != nil) {
    return [_cloudAnchorProviderARCore getSemanticLabelFraction:(NSInteger)label];
  }
  return 0.0f;
}

bool VROARSessioniOS::isRecordingSupported() const {
  // ARKit's camera session has no Simulator equivalent — recording needs a
  // physical device, same requirement as the AR session itself.
  return true;
}

bool VROARSessioniOS::isRecordingDepthSupported() const {
  if (@available(iOS 14.0, *)) {
    return [ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticSceneDepth];
  }
  return false;
}

void VROARSessioniOS::startRecording(const VROARRecordingConfig &config,
                                     std::function<void()> onSuccess,
                                     std::function<void(std::string error)> onFailure) {
  if (!_recorder) {
    _recorder.reset(new VROARSessionRecorderIOS());
  }

  // Depth is recorded only when the running configuration already delivers it:
  // turning it on here would re-run the session in the middle of the scan.
  VROARRecordingConfig recordingConfig = config;
  if (recordingConfig.depth) {
    bool depthActive = false;
    if (@available(iOS 14.0, *)) {
      if ([_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
        ARWorldTrackingConfiguration *worldConfig = (ARWorldTrackingConfiguration *)_sessionConfiguration;
        depthActive = (worldConfig.frameSemantics & ARFrameSemanticSceneDepth) != 0;
      }
    }
    if (!depthActive) {
      pinfo("VROARSession: depth recording requested but scene depth is not enabled on the session, recording without depth");
    }
    recordingConfig.depth = depthActive;
  }
  if (recordingConfig.maxExposureSeconds > 0 || recordingConfig.torch) {
    _recordingTorch = recordingConfig.torch;
    applyCaptureSettings(recordingConfig.maxExposureSeconds, recordingConfig.torch || _torchRequested);
  }
  _hasLastStill = false;
  _recorder->start(recordingConfig, onSuccess, onFailure);
}

void VROARSessioniOS::stopRecording(std::function<void(const VROARRecordingResult &result)> onStopped) {
  VROARRecordingResult result;
  if (_recorder) {
    result = _recorder->stop();
  } else {
    result.error = "Not recording";
  }
  _recordingTorch = false;
  if (_captureSettingsApplied) {
    applyCaptureSettings(0, _torchRequested);
    _captureSettingsApplied = false;
  }
  if (onStopped) {
    onStopped(result);
  }
}

VROARRecordingStatus VROARSessioniOS::getRecordingStatus() const {
  return _recorder ? _recorder->getStatus() : VROARRecordingStatus::None;
}

VROARCaptureConditions VROARSessioniOS::getCaptureConditions() const {
  std::lock_guard<std::mutex> lock(_captureMutex);
  return _captureMonitor.getConditions();
}

void VROARSessioniOS::applyCaptureSettings(double maxExposureSeconds, bool torch) {
  if (@available(iOS 16.0, *)) {
    if (![_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
      pinfo("VROARSession: exposure cap and torch need world tracking, leaving the camera as it is");
      return;
    }
    AVCaptureDevice *device = [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera];
    if (!device) {
      pinfo("VROARSession: no configurable capture device, leaving the camera as it is");
      return;
    }
    NSError *error = nil;
    if (![device lockForConfiguration:&error]) {
      pwarn("VROARSession: could not configure the camera: %s",
            error ? [error.localizedDescription UTF8String] : "unknown error");
      return;
    }
    if (maxExposureSeconds > 0) {
      CMTime cap = CMTimeMakeWithSeconds(maxExposureSeconds, 1000000);
      CMTime shortest = device.activeFormat.minExposureDuration;
      CMTime longest = device.activeFormat.maxExposureDuration;
      if (CMTimeCompare(cap, shortest) < 0) cap = shortest;
      if (CMTimeCompare(cap, longest) > 0) cap = longest;
      device.activeMaxExposureDuration = cap;
    } else {
      // kCMTimeInvalid returns the cap to the format's default
      device.activeMaxExposureDuration = kCMTimeInvalid;
    }
    if (device.hasTorch) {
      if (torch && [device isTorchModeSupported:AVCaptureTorchModeOn]) {
        device.torchMode = AVCaptureTorchModeOn;
      } else if (!torch) {
        device.torchMode = AVCaptureTorchModeOff;
      }
    }
    [device unlockForConfiguration];
    _captureSettingsApplied = maxExposureSeconds > 0 || torch;
  } else {
    pinfo("VROARSession: exposure cap and torch need iOS 16");
  }
}

bool VROARSessioniOS::setTorchEnabled(bool enabled, std::string *outError) {
  std::string error;
  if (@available(iOS 16.0, *)) {
    AVCaptureDevice *device = [_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]
        ? [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera] : nil;
    if (!device || !device.hasTorch) {
      error = "This camera has no torch";
    } else if (enabled && !device.torchAvailable) {
      error = "The torch is not available now; the phone may be too hot";
    } else {
      _torchRequested = enabled;
      NSError *lockError = nil;
      if ([device lockForConfiguration:&lockError]) {
        device.torchMode = enabled || _recordingTorch ? AVCaptureTorchModeOn : AVCaptureTorchModeOff;
        [device unlockForConfiguration];
        return true;
      }
      _torchRequested = false;
      error = lockError ? [lockError.localizedDescription UTF8String] : "Could not configure the camera";
    }
  } else {
    error = "The torch needs iOS 16";
  }
  if (outError) {
    *outError = error;
  }
  return false;
}

void VROARSessioniOS::maintainTorch() {
  if ((!_torchRequested && !_recordingTorch) || ++_torchCheckFrames < 60) {
    return;
  }
  _torchCheckFrames = 0;
  if (@available(iOS 16.0, *)) {
    if (![_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
      return;
    }
    AVCaptureDevice *device = [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera];
    if (device && device.torchAvailable && device.torchMode != AVCaptureTorchModeOn &&
        [device lockForConfiguration:nil]) {
      device.torchMode = AVCaptureTorchModeOn;
      [device unlockForConfiguration];
    }
  }
}

double VROARSessioniOS::currentISO() const {
  if (@available(iOS 16.0, *)) {
    if ([_sessionConfiguration isKindOfClass:[ARWorldTrackingConfiguration class]]) {
      AVCaptureDevice *device = [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera];
      if (device) {
        return device.ISO;
      }
    }
  }
  return -1;
}

void VROARSessioniOS::updateCaptureConditions(ARFrame *frame, double iso) {
  if (!frame) {
    return;
  }
  double exposure = -1;
  if (@available(iOS 13.0, *)) {
    exposure = frame.camera.exposureDuration > 0 ? frame.camera.exposureDuration : -1;
  }
  double light = frame.lightEstimate ? frame.lightEstimate.ambientIntensity : -1;
  VROMatrix4f transform = VROConvert::toMatrix4f(frame.camera.transform);
  std::lock_guard<std::mutex> lock(_captureMutex);
  _captureMonitor.update(frame.timestamp, transform, frame.camera.intrinsics.columns[0][0],
                         frame.camera.imageResolution.width, exposure, iso, light, true,
                         frame.camera.trackingState == ARTrackingStateNormal);
}

// A still at most every half second, and only once the camera has moved 20 cm or
// turned 8 degrees since the last: what ViroScan keeps from video anyway.
static const double kStillMinIntervalSeconds = 0.5;
static const double kStillMoveMetres = 0.2;
static const double kStillTurnDegrees = 8.0;

void VROARSessioniOS::maybeCaptureStill(ARFrame *frame) {
  if (@available(iOS 16.0, *)) {
    if (!frame || _stillInFlight || frame.camera.trackingState != ARTrackingStateNormal) {
      return;
    }
    VROMatrix4f transform = VROConvert::toMatrix4f(frame.camera.transform);
    if (_hasLastStill) {
      if (frame.timestamp - _lastStillTime < kStillMinIntervalSeconds) {
        return;
      }
      VROVector3f a(_lastStillTransform[12], _lastStillTransform[13], _lastStillTransform[14]);
      VROVector3f b(transform[12], transform[13], transform[14]);
      double trace = 0;
      for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
          trace += _lastStillTransform[i * 4 + j] * transform[i * 4 + j];
        }
      }
      double turn = std::acos(std::fmax(-1.0, std::fmin(1.0, (trace - 1.0) / 2.0))) * 180.0 / M_PI;
      if ((b - a).magnitude() < kStillMoveMetres && turn < kStillTurnDegrees) {
        return;
      }
    }
    _hasLastStill = true;
    _lastStillTransform = transform;
    _lastStillTime = frame.timestamp;
    _stillInFlight = true;

    std::weak_ptr<VROARSessioniOS> weakSelf = shared_from_this();
    [_session captureHighResolutionFrameWithCompletion:^(ARFrame *still, NSError *error) {
      std::shared_ptr<VROARSessioniOS> strongSelf = weakSelf.lock();
      if (!strongSelf) {
        return;
      }
      if (still && strongSelf->_recorder) {
        strongSelf->_recorder->recordStill(still);
      } else if (error) {
        pwarn("VROARSession: high-resolution capture failed: %s", [error.localizedDescription UTF8String]);
      }
      strongSelf->_stillInFlight = false;
    }];
  }
}

std::shared_ptr<VROTexture> VROARSessioniOS::getSemanticTexture() {
  static int diagCounter = 0;
  bool log = (++diagCounter % 60 == 0); // log once per ~second

  if (!_semanticModeEnabled) {
    return nullptr;
  }
  if (_cloudAnchorProviderARCore == nil) {
    if (log) pinfo("[Semantics] getSemanticTexture: _cloudAnchorProviderARCore=nil");
    return nullptr;
  }

  CVPixelBufferRef semanticBuf = [_cloudAnchorProviderARCore getSemanticImage];
  if (semanticBuf == nil) {
    if (log) pinfo("[Semantics] getSemanticTexture: semanticImage=nil (ARCore not producing yet)");
    return nullptr;
  }
  if (log) pinfo("[Semantics] getSemanticTexture: got buf %zux%zu", CVPixelBufferGetWidth(semanticBuf), CVPixelBufferGetHeight(semanticBuf));

  if (!_videoTextureCache) {
    if (log) pwarn("[Semantics] getSemanticTexture: no video texture cache");
    return nullptr;
  }

  // Use CVOpenGLESTextureCacheCreateTextureFromImage (via _videoTextureCache) to create
  // an immediately-valid GL texture from the CVPixelBuffer. The CPU-data+VROData approach
  // fails because getSubstrate(false) returns null for un-hydrated textures, causing the
  // geometry binder to fall back to a blank texture (all zeros → all blue in debug mode).
  std::unique_ptr<VROTextureSubstrate> substrate =
      // GL_R8=0x8229, GL_RED=0x1903, GL_UNSIGNED_BYTE=0x1401 (GLES3 single-channel R8 for kCVPixelFormatType_OneComponent8)
      _videoTextureCache->createTextureSubstrate(semanticBuf, 0x8229, 0x1903, 0x1401, 0);
  if (!substrate) {
    if (log) pwarn("[Semantics] getSemanticTexture: failed to create substrate from CVPixelBuffer");
    return nullptr;
  }

  return std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                      VROTextureInternalFormat::R8,
                                      std::move(substrate));
}

std::shared_ptr<VROTexture> VROARSessioniOS::getSemanticConfidenceTexture() {
  // The ARCore iOS SDK does not expose a per-pixel confidence image.
  // Return a 1×1 all-white texture (conf = 1.0) so the shader produces hard alpha
  // edges — identical to the previous discard behaviour on this platform.
  if (!_defaultConfidenceTexture) {
    static const uint8_t white = 255;
    auto data = std::make_shared<VROData>((void *)&white, 1, VRODataOwnership::Copy);
    std::vector<std::shared_ptr<VROData>> dataVec{ data };
    std::vector<uint32_t> mipSizes;
    _defaultConfidenceTexture = std::make_shared<VROTexture>(
        VROTextureType::Texture2D, VROTextureFormat::R8, VROTextureInternalFormat::R8,
        false, VROMipmapMode::None,
        dataVec, 1, 1, mipSizes);
    _defaultConfidenceTexture->setMinificationFilter(VROFilterMode::Nearest);
    _defaultConfidenceTexture->setMagnificationFilter(VROFilterMode::Nearest);
    _defaultConfidenceTexture->setWrapS(VROWrapMode::Clamp);
    _defaultConfidenceTexture->setWrapT(VROWrapMode::Clamp);
  }
  return _defaultConfidenceTexture;
}

#pragma mark - VROARKitSessionDelegate

@interface VROARKitSessionDelegate ()

@property(readwrite, nonatomic) std::weak_ptr<VROARSessioniOS> session;

@end

@implementation VROARKitSessionDelegate

- (id)initWithSession:(std::shared_ptr<VROARSessioniOS>)session {
  self = [super init];
  if (self) {
    self.session = session;
  }
  return self;
}

- (void)session:(ARSession *)session didUpdateFrame:(ARFrame *)frame {
  std::shared_ptr<VROARSessioniOS> vSession = self.session.lock();
  if (vSession) {
    VROPlatformDispatchAsyncRenderer(
        [vSession, frame] { vSession->setFrame(frame); });
  }
}

- (void)session:(ARSession *)session
    didAddAnchors:(NSArray<ARAnchor *> *)anchors {
  std::shared_ptr<VROARSessioniOS> vSession = self.session.lock();
  if (vSession) {
    VROPlatformDispatchAsyncRenderer([vSession, anchors] {
      for (ARAnchor *anchor in anchors) {
        vSession->addAnchor(anchor);
      }
    });
  }
}

- (void)session:(ARSession *)session
    didUpdateAnchors:(NSArray<ARAnchor *> *)anchors {
  std::shared_ptr<VROARSessioniOS> vSession = self.session.lock();
  if (vSession) {
    VROPlatformDispatchAsyncRenderer([vSession, anchors] {
      for (ARAnchor *anchor in anchors) {
        vSession->updateAnchor(anchor);
      }
    });
  }
}

- (void)session:(ARSession *)session
    didRemoveAnchors:(NSArray<ARAnchor *> *)anchors {
  std::shared_ptr<VROARSessioniOS> vSession = self.session.lock();
  if (vSession) {
    VROPlatformDispatchAsyncRenderer([vSession, anchors] {
      for (ARAnchor *anchor in anchors) {
        vSession->removeAnchor(anchor);
      }
    });
  }
}

@end

#endif

