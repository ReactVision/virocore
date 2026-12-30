//
//  VROARSessionARCore.cpp
//  ViroKit
//
//  Created by Raj Advani on 9/27/17.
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

#include "VROARSessionARCore.h"
#include <sstream>
#include "VROARCameraARCore.h"
#include "VROARAnchor.h"
#include "VROGeospatialAnchor.h"
#include "VROARHitTestResult.h"
#include "VROTextureSubstrateOpenGL.h"
#include "VRODriverOpenGL.h"
#include "VROARImageTargetAndroid.h"
#include "VROARPlaneAnchor.h"
#include "VROCameraTexture.h"
#include "VROCloudAnchorProviderARCore.h"
#include "VROCloudAnchorProviderReactVision.h"
#include <fstream>

#ifndef RVCCA_AVAILABLE
#  define RVCCA_AVAILABLE 0
#endif
#if RVCCA_AVAILABLE
#  include "ReactVisionCCA/RVCCAGeospatialProvider.h"
#  include "ReactVisionCCA/RVCCACloudAnchorProvider.h"
#endif
#include "VRODriver.h"
#include "VROFrameSynchronizer.h"
#include "VROLog.h"
#include "VROPlatformUtil.h"
#include "VROReactVisionAuth.h"
#include "VROScene.h"
#include "VROStringUtil.h"
#include "VROTexture.h"
#include "VROTextureSubstrateOpenGL.h"
#include <VROImageAndroid.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

static bool kDebugTracking = false;

// When false (default), per-frame depth-texture update diagnostic logs are suppressed.
static const bool kDebugDepthTextureLogs = false;

// ARCore works depth out from the camera's movement, and normally has it back within 3 s of moving.
static const float kDepthStallMovement = 0.25f;
static const float kDepthStallMinStep = 0.03f;
static const double kDepthStallMs = 4000;
static const int kMaxDepthRestarts = 4;
static const double kDepthOffMs = 1500;   // turned on again within 10 frames, depth carries on as it was

// Generate a random UUID v4 string (xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx).
static std::string generateUUID() {
    uint8_t b[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        read(fd, b, sizeof(b));
        close(fd);
    } else {
        // Fallback: zero-filled (shouldn't happen on Android).
        memset(b, 0, sizeof(b));
    }
    b[6] = (b[6] & 0x0f) | 0x40; // version 4
    b[8] = (b[8] & 0x3f) | 0x80; // variant bits
    char buf[37];
    snprintf(buf, sizeof(buf),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0],b[1],b[2],b[3], b[4],b[5], b[6],b[7],
             b[8],b[9], b[10],b[11],b[12],b[13],b[14],b[15]);
    return std::string(buf);
}

// Minimum plane size filter to prevent small artifacts from being detected
// Planes smaller than this threshold will be ignored
static const float kMinPlaneExtent = 0.10f;  // 10cm minimum size in any dimension

VROARSessionARCore::VROARSessionARCore(std::shared_ptr<VRODriverOpenGL> driver)
    : VROARSession(VROTrackingType::DOF6, VROWorldAlignment::Gravity),
      // AmbientIntensity: VROARFrameARCore reads the pixel intensity and colour correction, which
      // ARCore returns as zero in any other mode. Nothing reads the HDR estimate yet.
      _lightingMode(arcore::LightingMode::AmbientIntensity),
      _planeFindingMode(arcore::PlaneFindingMode::Horizontal),
      _updateMode(arcore::UpdateMode::Blocking),
      _cloudAnchorMode(arcore::CloudAnchorMode::Enabled),
      _focusMode(arcore::FocusMode::FIXED_FOCUS),
      _depthMode(arcore::DepthMode::Disabled),
      _semanticMode(arcore::SemanticMode::Disabled),
      _geospatialMode(arcore::GeospatialMode::Disabled),
      _cameraTextureId(0),
      _displayRotation(VROARDisplayRotation::R0), _rotatedImageDataLength(0),
      _rotatedImageData(nullptr),
      _driver(driver) {

  _session = nullptr;
  _frame = nullptr;
  _frameCount = 0;
}

void VROARSessionARCore::setARCoreSession(
    arcore::Session *session,
    std::shared_ptr<VROFrameSynchronizer> synchronizer) {
  _session = session;
  _synchronizer = synchronizer;

  if (getImageTrackingImpl() == VROImageTrackingImpl::ARCore) {
    _currentARCoreImageDatabase = _session->createAugmentedImageDatabase();
  }

  _cloudAnchorProvider =
      std::make_shared<VROCloudAnchorProviderARCore>(shared_from_this());
  _synchronizer->addFrameListener(_cloudAnchorProvider);
  _frame = _session->createFrame();
}

GLuint VROARSessionARCore::getCameraTextureId() const {
  return _cameraTextureId;
}

void VROARSessionARCore::invalidateCameraTexture() {
  // The EGL context that owned _cameraTextureId has already been destroyed.
  // Do NOT call glDeleteTextures — the ID is invalid in the new context and
  // the old context is gone, so there is nothing to release on the GPU side.
  // Simply forget the ID and the backing texture so initCameraTexture() will
  // allocate fresh GL objects in the new context on the next renderFrame().
  _cameraTextureId = 0;
  _background.reset();
  pinfo("AR camera texture invalidated after EGL context loss");
}

void VROARSessionARCore::initCameraTexture(
    std::shared_ptr<VRODriverOpenGL> driver) {
  passert_msg(_session != nullptr,
              "ARCore must be installed before setting camera texture");

  // If the camera texture already exists (e.g. AR→AR scene switch on the same renderer),
  // reuse it rather than leaking the old GL texture and creating a new one.
  // Re-registering satisfies the ARCore requirement to call setCameraTextureName after
  // every pause/resume cycle.
  if (_cameraTextureId != 0) {
    _session->setCameraTextureName(_cameraTextureId);
    return;
  }

  // Generate the background texture
  glGenTextures(1, &_cameraTextureId);

  glBindTexture(GL_TEXTURE_EXTERNAL_OES, _cameraTextureId);
  glTexParameterf(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameterf(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  std::unique_ptr<VROTextureSubstrate> substrate =
      std::unique_ptr<VROTextureSubstrateOpenGL>(new VROTextureSubstrateOpenGL(
          GL_TEXTURE_EXTERNAL_OES, _cameraTextureId, driver, true));
  _background = std::make_shared<VROTexture>(VROTextureType::TextureEGLImage,
                                             VROTextureInternalFormat::RGBA8,
                                             std::move(substrate));

  _session->setCameraTextureName(_cameraTextureId);
}

VROARSessionARCore::~VROARSessionARCore() {
  if (_frame) {
    delete (_frame);
  }
  // A session destroyed mid-recording (its view torn down before the stop ran) would
  // otherwise keep the Java ARScene alive through this global ref.
  setRecordingJavaCallback(nullptr);

  // Remove all anchors
  pinfo("Removing all anchors (%d) from session", (int)_anchors.size());

  std::vector<std::shared_ptr<VROARAnchorARCore>> anchorsToRemove = _anchors;
  for (std::shared_ptr<VROARAnchorARCore> anchor : anchorsToRemove) {
    removeAnchor(anchor);
    if (kDebugTracking) {
      pinfo("   Removed anchor %p on session destroy", anchor->getId().c_str());
    }
  }

  if (_session != nullptr) {
    pinfo("Destroying ARCore session");

    // Deleting the session could take a few seconds, so to prevent blocking the
    // main thread, they recommend pausing the session, then deleting on a
    // background thread! This object is gone by the time that runs.
    _session->pause();
    arcore::Session *session = _session;
    VROPlatformDispatchAsyncBackground([session] { delete (session); });

    if (_currentARCoreImageDatabase != nullptr) {
      delete (_currentARCoreImageDatabase);
    }
  }

  if (_rotatedImageData != nullptr) {
    free(_rotatedImageData);
  }
}

#pragma mark - Lifecycle and Setup

void VROARSessionARCore::run() {
  _paused = false;
  if (_session != nullptr) {
    // ARCore requires setCameraTextureName to be called after every pause/resume cycle.
    // Re-register here so the camera stream is always wired to our OES texture before
    // ArSession_resume() opens the camera hardware.
    if (_cameraTextureId != 0) {
      _session->setCameraTextureName(_cameraTextureId);
    }
    _session->resume();
    pinfo("AR session resumed");
  } else {
    pinfo("AR session not resumed: has not yet been configured");
  }
}

void VROARSessionARCore::pause() {
  _paused = true;
  if (_session != nullptr) {
    _session->pause();
    pinfo("AR session paused");
  } else {
    pinfo("AR session not paused: has not yet been configured");
  }
}

bool VROARSessionARCore::isReady() const {
  return getScene() != nullptr && _session != nullptr;
}

void VROARSessionARCore::resetSession(bool resetTracking, bool removeAnchors) {
  return; // no-op
}

bool VROARSessionARCore::setAnchorDetection(
    std::set<VROAnchorDetection> types) {
  std::set<VROAnchorDetection>::iterator it;

  bool planesHorizontal = false;
  bool planesVertical = false;

  for (it = types.begin(); it != types.end(); it++) {
    VROAnchorDetection type = *it;
    switch (type) {
    case VROAnchorDetection::PlanesHorizontal:
      planesHorizontal = true;
      break;
    case VROAnchorDetection::PlanesVertical:
      planesVertical = true;
      break;
    }
  }

  arcore::PlaneFindingMode newMode;
  if (planesHorizontal && planesVertical) {
    newMode = arcore::PlaneFindingMode::HorizontalAndVertical;
  } else if (planesHorizontal) {
    newMode = arcore::PlaneFindingMode::Horizontal;
  } else if (planesVertical) {
    newMode = arcore::PlaneFindingMode::Vertical;
  } else {
    newMode = arcore::PlaneFindingMode::Disabled;
  }

  // Avoid unnecessary reconfiguration if mode hasn't changed
  if (_planeFindingMode == newMode) {
    return true;
  }

  _planeFindingMode = newMode;
  return updateARCoreConfig();
}

void VROARSessionARCore::setReactVisionConfig(const std::string &apiKey,
                                              const std::string &projectId,
                                              const std::string &endpoint) {
  _rvApiKey    = apiKey;
  _rvProjectId = projectId;
  _rvEndpoint  = endpoint;
  // Credentials supplied — activate the ReactVision cloud anchor provider.
  setCloudAnchorProvider(VROCloudAnchorProvider::ReactVision);
#if RVCCA_AVAILABLE
  // Also initialize the geospatial metadata provider so rvFindNearbyGeospatialAnchors,
  // rvGetGeospatialAnchor, etc. work whenever provider="reactvision" is set.
  // This must NOT enable ARCore geospatial mode (VPS) — that belongs to provider="arcore".
  if (!_geospatialProviderRV && !_rvApiKey.empty() && !_rvProjectId.empty()) {
    ReactVisionCCA::RVCCAGeospatialProvider::Config cfg;
    cfg.apiKey    = _rvApiKey;
    cfg.projectId = _rvProjectId;
    if (!_rvEndpoint.empty()) cfg.endpoint = _rvEndpoint;
    _geospatialProviderRV = std::make_shared<ReactVisionCCA::RVCCAGeospatialProvider>(cfg);
    pinfo("VROARSessionARCore: ReactVision Geospatial provider initialized");
  }
#endif
}

bool VROARSessionARCore::rvHasCredentials() const {
  return VROReactVisionAuth::get().hasCredentials(_rvApiKey);
}

void VROARSessionARCore::setCloudAnchorProvider(
    VROCloudAnchorProvider provider) {

  if (provider == VROCloudAnchorProvider::ReactVision) {
    // ReactVision uses its own network backend and bypasses ARCore cloud anchors
    // entirely (see hostCloudAnchor / resolveCloudAnchor — the _cloudAnchorProviderRV
    // check short-circuits before _cloudAnchorMode is ever consulted).
    // Do NOT call updateARCoreConfig() here: there is nothing to reconfigure for
    // ARCore, and an unnecessary Pause/Configure/Resume resets VIO — causing
    // "Insufficient visual features" when hostCloudAnchor runs in the same
    // renderer-task batch.
    bool hasKey = !_rvApiKey.empty() && !_rvProjectId.empty();
    if (!hasKey && !VROReactVisionAuth::get().hasSession()) {
      pwarn("VROARSessionARCore: no ReactVision API key and project id from "
            "setReactVisionConfig() and no session: ReactVision Cloud Anchors unavailable.");
    } else if (!_cloudAnchorProviderRV) {
      _cloudAnchorProviderRV = std::make_shared<VROCloudAnchorProviderReactVision>(
          shared_from_this(), _rvApiKey, _rvProjectId, _rvEndpoint);
      // Improvement 1 + 6B: register as frame listener so onFrameDidRender()
      // drives multi-frame host accumulation and resolve localization.
      if (_synchronizer) {
        _synchronizer->addFrameListener(_cloudAnchorProviderRV);
      }
    }
    return;
  }

  // Tear down RV provider when switching to ARCore or None
  if (_cloudAnchorProviderRV && _synchronizer) {
    _synchronizer->removeFrameListener(_cloudAnchorProviderRV);
  }
  _cloudAnchorProviderRV.reset();

  arcore::CloudAnchorMode newMode = (provider == VROCloudAnchorProvider::None)
    ? arcore::CloudAnchorMode::Disabled
    : arcore::CloudAnchorMode::Enabled;

  // Avoid unnecessary reconfiguration if mode hasn't changed
  if (_cloudAnchorMode == newMode) {
    return;
  }

  _cloudAnchorMode = newMode;
  updateARCoreConfig();
}

void VROARSessionARCore::setAutofocus(bool enabled) {
  arcore::FocusMode newMode = enabled ? arcore::FocusMode::AUTO_FOCUS : arcore::FocusMode::FIXED_FOCUS;

  // Avoid unnecessary reconfiguration if mode hasn't changed
  if (_focusMode == newMode) {
    return;
  }

  _focusMode = newMode;
  updateARCoreConfig();
}

bool VROARSessionARCore::isCameraAutoFocusEnabled() {
  if (_focusMode == arcore::FocusMode::AUTO_FOCUS) {
    return true;
  }
  return false;
}

void VROARSessionARCore::setDisplayGeometry(VROARDisplayRotation rotation,
                                            int width, int height) {
  _width = width;
  _height = height;
  _displayRotation = rotation;
  if (_session) {
    _session->setDisplayGeometry((int)rotation, width, height);
  }
}

bool VROARSessionARCore::configure(arcore::LightingMode lightingMode,
                                   arcore::PlaneFindingMode planeFindingMode,
                                   arcore::UpdateMode updateMode,
                                   arcore::CloudAnchorMode cloudAnchorMode,
                                   arcore::DepthMode depthMode,
                                   arcore::SemanticMode semanticMode,
                                   arcore::GeospatialMode geospatialMode) {
  _lightingMode = lightingMode;
  _planeFindingMode = planeFindingMode;
  _updateMode = updateMode;
  _cloudAnchorMode = cloudAnchorMode;
  _depthMode = depthMode;
  _semanticMode = semanticMode;
  _geospatialMode = geospatialMode;

  return updateARCoreConfig();
}

bool VROARSessionARCore::updateARCoreConfig() {
  passert_msg(_session != nullptr,
              "ARCore must be installed before configuring session");

  // Check if depth mode is supported on this device
  arcore::DepthMode effectiveDepthMode = _depthMode;
  if (_depthMode != arcore::DepthMode::Disabled) {
    if (!_session->isDepthModeSupported(_depthMode)) {
      pwarn("⚠️ Requested depth mode %d not supported on this device, falling back to DISABLED",
            (int)_depthMode);
      effectiveDepthMode = arcore::DepthMode::Disabled;
    }
  }

  // Check if semantic mode is supported on this device
  arcore::SemanticMode effectiveSemanticMode = _semanticMode;
  if (_semanticMode != arcore::SemanticMode::Disabled) {
    if (!_session->isSemanticModeSupported(_semanticMode)) {
      pwarn("⚠️ Requested semantic mode %d not supported on this device, falling back to DISABLED",
            (int)_semanticMode);
      effectiveSemanticMode = arcore::SemanticMode::Disabled;
    }
  }

  // Check if geospatial mode is supported on this device
  // This prevents the configuration loop when play-services-location is not linked
  arcore::GeospatialMode effectiveGeospatialMode = _geospatialMode;
  if (_geospatialMode != arcore::GeospatialMode::Disabled) {
    if (!_session->isGeospatialModeSupported(_geospatialMode)) {
      pwarn("⚠️ Requested geospatial mode not supported (missing play-services-location or API key?), falling back to DISABLED");
      effectiveGeospatialMode = arcore::GeospatialMode::Disabled;
    }
  }

  // ARCore Augmented Faces (front camera) requires:
  //   - PlaneFinding    = DISABLED          (plane detection incompatible with front camera)
  //   - LightEstimation = AMBIENT_INTENSITY  (ENVIRONMENTAL_HDR not supported)
  //   - CloudAnchors    = DISABLED          (world tracking required for cloud anchors)
  // Override these when front camera mode is active.
  arcore::LightingMode effectiveLightingMode = _lightingMode;
  arcore::PlaneFindingMode effectivePlaneFindingMode = _planeFindingMode;
  // Once cloud anchors have been disabled for Augmented Faces, they cannot
  // be re-enabled without recreating the session. Track whether this session
  // has ever used Augmented Faces to keep cloud anchors disabled.
  arcore::CloudAnchorMode effectiveCloudAnchorMode = _cloudAnchorMode;
  if (_frontCameraEnabled) {
      effectiveLightingMode     = arcore::LightingMode::AmbientIntensity;
      effectivePlaneFindingMode = arcore::PlaneFindingMode::Disabled;
      effectiveCloudAnchorMode  = arcore::CloudAnchorMode::Disabled;
      _cloudAnchorsDisabledForFaceMode = true;
      pinfo("ViroARCore: Augmented Faces — overriding lighting=Ambient, planes=Disabled, cloudAnchors=Disabled");
  } else if (_cloudAnchorsDisabledForFaceMode) {
      // After Augmented Faces, ARCore cannot restore ENVIRONMENTAL_HDR lighting
      // or re-enable cloud anchors without recreating the session.
      // Keep both disabled for the remainder of this session.
      effectiveLightingMode    = arcore::LightingMode::AmbientIntensity;
      effectiveCloudAnchorMode = arcore::CloudAnchorMode::Disabled;
      pinfo("ViroARCore: keeping lighting=Ambient, cloudAnchors=Disabled after prior face mode session");
  }

  arcore::Config *config =
      _session->createConfig(effectiveLightingMode, effectivePlaneFindingMode, _updateMode,
                             effectiveCloudAnchorMode, _focusMode, effectiveDepthMode, effectiveSemanticMode, effectiveGeospatialMode);
  config->setTorchEnabled((_torchRequested || _recordingTorch) && !_frontCameraEnabled);

  if (getImageTrackingImpl() == VROImageTrackingImpl::ARCore &&
      _currentARCoreImageDatabase) {
    config->setAugmentedImageDatabase(_currentARCoreImageDatabase);
  }

  // Front camera / Augmented Faces mode
  if (_frontCameraEnabled) {
    config->setAugmentedFaceMode(true);
  }

  // ARCore requires the session to be paused before calling configure() or setCameraConfig().
  _session->pause();

  // Reselect camera config for the correct facing direction while paused.
  // Must be done after pause() and before configure().
  // Always call selectCameraConfig when the facing direction changes — both
  // front→back and back→front require an explicit hardware switch.
  if (_frontCameraEnabled) {
      _session->selectCameraConfig(true);
  } else if (_cloudAnchorsDisabledForFaceMode) {
      // Switching back to back camera after face mode — must explicitly
      // reselect back camera hardware config (front was selected for face mode).
      _session->selectCameraConfig(false);
  }

  arcore::ConfigStatus status = _session->configure(config);
  delete (config);

  // If configure fails with Augmented Face mode, ARCore does not support front
  // camera without face tracking on this device.  Revert: reselect back camera
  // config and reconfigure with the original (back camera) settings so the
  // session resumes cleanly.  Clear _frontCameraEnabled so texcoord swaps
  // do not corrupt the back camera feed.
  if (status != arcore::ConfigStatus::Success && _frontCameraEnabled) {
    pwarn("ViroARCore: Augmented Face Mode (front camera) not supported — reverting to back camera");
    _frontCameraEnabled = false;

    // Reselect back camera hardware config while still paused.
    _session->selectCameraConfig(false);

    // Reconfigure with back-camera settings. After Augmented Faces, ARCore
    // cannot restore ENVIRONMENTAL_HDR or cloud anchors without recreating the
    // session — keep both at the degraded values for this session's lifetime.
    arcore::Config *backConfig =
        _session->createConfig(arcore::LightingMode::AmbientIntensity,
                               _planeFindingMode, _updateMode,
                               arcore::CloudAnchorMode::Disabled, _focusMode, effectiveDepthMode,
                               effectiveSemanticMode, effectiveGeospatialMode);
    backConfig->setTorchEnabled(_torchRequested || _recordingTorch);
    status = _session->configure(backConfig);
    delete (backConfig);
    if (status == arcore::ConfigStatus::Success) {
      pinfo("ViroARCore: reverted to back camera successfully");
    } else {
      pwarn("ViroARCore: back camera revert also failed (status %d)", (int)status);
    }
  }

  if (_paused) {
    // configure() needs the session paused; leave it so; run() resumes it with the new config
    if (status != arcore::ConfigStatus::Success) {
      pwarn("Failed to configure AR session (status %d)", (int)status);
    }
    return status == arcore::ConfigStatus::Success;
  }
  if (status == arcore::ConfigStatus::Success) {
    _session->resume();
    // After pause→configure→resume the camera hardware stream is reset.
    // Re-register the camera texture name so ARCore reconnects its internal
    // camera→OES-texture pipeline before the first update().  Without this,
    // the Mali GPU driver fails to allocate the EGL image that backs the
    // external OES texture (BAD ALLOC from gles_texture_egl_image_get_2d_template),
    // which causes the camera feed to freeze after scene navigation.
    if (_cameraTextureId != 0) {
      _session->setCameraTextureName(_cameraTextureId);
    }
    // After pause→configure→resume, ArFrame's internal state is stale.
    // Any ArFrame_acquire* call on _frame before the next update() may
    // access freed ARCore-internal memory (SEGV_MAPERR).  Drive one update
    // now so _frame is valid for any code that runs before the GL render loop
    // gets a chance to call updateFrame() again (e.g. hostCloudAnchor queued
    // in the same renderer-task batch as setReactVisionConfig).
    if (_frame) {
      _session->update(_frame);
    }
    return true;
  } else {
    pwarn("Failed to configure AR session (status %d)", (int)status);
    _session->resume();
    // Re-register camera texture on failed configure as well — the session
    // was still paused/resumed and the camera stream was reset.
    if (_cameraTextureId != 0) {
      _session->setCameraTextureName(_cameraTextureId);
    }
    if (_frame) {
      _session->update(_frame);
    }
    return false;
  }
}

void VROARSessionARCore::setScene(std::shared_ptr<VROScene> scene) {
  VROARSession::setScene(scene);
}

void VROARSessionARCore::setDelegate(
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

void VROARSessionARCore::setViewport(VROViewport viewport) {
  _viewport = viewport;
}

void VROARSessionARCore::setOrientation(VROCameraOrientation orientation) {
  _orientation = orientation;
}

void VROARSessionARCore::setWorldOrigin(VROMatrix4f relativeTransform) {
  // no-op on Android
}

#pragma mark - AR Image Targets

void VROARSessionARCore::loadARImageDatabase(
    std::shared_ptr<VROARImageDatabase> arImageDatabase) {
  std::weak_ptr<VROARSessionARCore> w_arsession = shared_from_this();
  VROPlatformDispatchAsyncBackground([arImageDatabase, w_arsession] {
    std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
    if (arsession) {

      // load the image database from the given fileBuffer
      arcore::AugmentedImageDatabase *loadedDatabase =
          arsession->_session->createAugmentedImageDatabase(
              arImageDatabase->getFileData(), arImageDatabase->getLength());

      // add all the image targets to the database that were added through
      // addARImageTarget
      for (int i = 0; i < arsession->_imageTargets.size(); i++) {
        arsession->addTargetToDatabase(arsession->_imageTargets[i],
                                       loadedDatabase);
      }

      // update the ARCore config on the renderer thread
      VROPlatformDispatchAsyncRenderer([w_arsession, loadedDatabase] {
        std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
        if (arsession) {
          arsession->_currentARCoreImageDatabase = loadedDatabase;
          arsession->updateARCoreConfig();
        }
      });
    }
  });
}

void VROARSessionARCore::unloadARImageDatabase() {
  std::weak_ptr<VROARSessionARCore> w_arsession = shared_from_this();
  VROPlatformDispatchAsyncBackground([w_arsession] {
    std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
    if (arsession) {

      // create an empty image database
      arcore::AugmentedImageDatabase *database =
          arsession->_session->createAugmentedImageDatabase();

      // add all the image targets to the database that were added through
      // addARImageTarget
      for (int i = 0; i < arsession->_imageTargets.size(); i++) {
        arsession->addTargetToDatabase(arsession->_imageTargets[i], database);
      }

      // update the ARCore config on the renderer thread
      VROPlatformDispatchAsyncRenderer([w_arsession, database] {
        std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
        if (arsession) {
          arsession->_currentARCoreImageDatabase = database;
          arsession->updateARCoreConfig();
        }
      });
    }
  });
}

void VROARSessionARCore::addARImageTarget(
    std::shared_ptr<VROARImageTarget> target) {
  // on Android we always use Viro tracking implementation
  target->initWithTrackingImpl(getImageTrackingImpl());
  if (getImageTrackingImpl() == VROImageTrackingImpl::ARCore) {
    _imageTargets.push_back(target);
    std::weak_ptr<VROARSessionARCore> w_arsession = shared_from_this();
    VROPlatformDispatchAsyncBackground([target, w_arsession] {
      std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
      if (arsession) {
        arsession->addTargetToDatabase(target,
                                       arsession->_currentARCoreImageDatabase);
        // update the ARCore config on the renderer thread
        VROPlatformDispatchAsyncRenderer([w_arsession] {
          std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
          if (arsession) {
            arsession->updateARCoreConfig();
          }
        });
      }
    });
  }
}

void VROARSessionARCore::removeARImageTarget(
    std::shared_ptr<VROARImageTarget> target) {
  if (getImageTrackingImpl() == VROImageTrackingImpl::ARCore) {
    // First, we remove the target from the list of targets
    _imageTargets.erase(
        std::remove_if(_imageTargets.begin(), _imageTargets.end(),
                       [target](std::shared_ptr<VROARImageTarget> candidate) {
                         return candidate == target;
                       }),
        _imageTargets.end());

    arcore::AugmentedImageDatabase *oldDatabase = _currentARCoreImageDatabase;
    _currentARCoreImageDatabase = _session->createAugmentedImageDatabase();
    std::weak_ptr<VROARSessionARCore> w_arsession = shared_from_this();
    VROPlatformDispatchAsyncBackground([w_arsession, target] {
      std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
      if (arsession) {
        // Now add all the targets back into the database...
        for (int i = 0; i < arsession->_imageTargets.size(); i++) {
          arsession->addTargetToDatabase(
              arsession->_imageTargets[i],
              arsession->_currentARCoreImageDatabase);
        }

        // update the ARCore config on the renderer thread
        VROPlatformDispatchAsyncRenderer([w_arsession] {
          std::shared_ptr<VROARSessionARCore> arsession = w_arsession.lock();
          if (arsession) {
            // then "update" the config with the new target database.
            arsession->updateARCoreConfig();
          }
        });
      }
    });

    delete (oldDatabase);
  }
}

// Note: this function should be called on a background thread (as per guidance
// by ARCore for the
//       addImageWithPhysicalSize function).
void VROARSessionARCore::addTargetToDatabase(
    std::shared_ptr<VROARImageTarget> target,
    arcore::AugmentedImageDatabase *database) {
  std::shared_ptr<VROARImageTargetAndroid> targetAndroid =
      std::dynamic_pointer_cast<VROARImageTargetAndroid>(target);

  // a target w/o an image means it came from the database, so do nothing with
  // them!
  if (!targetAndroid->getImage()) {
    return;
  }

  std::shared_ptr<VROImageAndroid> imageAndroid =
      std::dynamic_pointer_cast<VROImageAndroid>(targetAndroid->getImage());

  size_t length;
  size_t stride;
  uint8_t *grayscaleImage = imageAndroid->getGrayscaleData(&length, &stride);
  int32_t outIndex;

  int width = imageAndroid->getWidth();
  int height = imageAndroid->getHeight();
  rotateImageForOrientation(&grayscaleImage, &width, &height, &stride,
                            target->getOrientation());

  arcore::AugmentedImageDatabaseStatus status = database->addImageWithPhysicalSize(
      targetAndroid->getId().c_str(), grayscaleImage, width, height,
      (int32_t)stride, target->getPhysicalWidth(), &outIndex);

  // Free that grayscaleImage now that we're done with it.
  free(grayscaleImage);
}

void VROARSessionARCore::rotateImageForOrientation(
    uint8_t **grayscaleImage, int *width, int *height, size_t *stride,
    VROImageOrientation orientation) {
  int length = (*width) * (*height);
  if (orientation == VROImageOrientation::Up) {
    *stride = (size_t)*width;
    uint8_t *rotatedImage = new uint8_t[length];
    memcpy(rotatedImage, *grayscaleImage, (size_t)length);
    *grayscaleImage = rotatedImage;
    return;
  } else if (orientation == VROImageOrientation::Down) {
    // if the image is "upside down" then just reverse it...
    *stride = (size_t)*width;
    uint8_t *rotatedImage = new uint8_t[length];
    int index;
    for (int i = 0; i < *height; i++) {
      for (int j = 0; j < *width; j++) {
        index = j + i * *width;
        rotatedImage[index] = (*grayscaleImage)[length - 1 - index];
      }
    }
    *grayscaleImage = rotatedImage;
  } else if (orientation == VROImageOrientation::Left) {
    // if the image is to the "Left" then rotate it CW by 90 degrees
    uint8_t *rotatedImage = new uint8_t[length];

    for (int i = 0; i < *width; i++) {
      for (int j = 0; j < *height; j++) {
        rotatedImage[j + i * *height] =
            (*grayscaleImage)[(*height - 1 - j) * *width + i];
      }
    }

    // since we rotated, swap the width and height.
    int tempWidth = *width;
    *width = *height;
    *height = tempWidth;

    // set the stride to the new width
    *stride = (size_t)*width;

    // set the grayscaleImage to the rotatedImage.
    *grayscaleImage = rotatedImage;

  } else if (orientation == VROImageOrientation::Right) {
    // if the image is to the "Right" then rotate it CCW by 90 degrees
    uint8_t *rotatedImage = new uint8_t[length];

    for (int i = 0; i < *width; i++) {
      for (int j = 0; j < *height; j++) {
        rotatedImage[j + i * *height] =
            (*grayscaleImage)[(*width) * (j + 1) - i - 1];
      }
    }

    // since we rotated, swap the width and height.
    int tempWidth = *width;
    *width = *height;
    *height = tempWidth;

    // set the stride to the new width
    *stride = (size_t)*width;

    // set the grayscaleImage to the rotatedImage.
    *grayscaleImage = rotatedImage;
  }
}

#pragma mark - Anchors

void VROARSessionARCore::addAnchor(std::shared_ptr<VROARAnchor> anchor) {
  std::shared_ptr<VROARAnchorARCore> vAnchor =
      std::dynamic_pointer_cast<VROARAnchorARCore>(anchor);
  passert(vAnchor);

  // Add the anchor under both its keys: the top-level anchor key and the
  // trackable key. The former keeps anchors we've created and attached to
  // trackables from being treated as "new" anchors in processUpdatedAnchors.
  if (vAnchor->getAnchorInternal()) {
    _nativeAnchorMap[VROStringUtil::toString64(
        vAnchor->getAnchorInternal()->getId())] = vAnchor;
  }
  _nativeAnchorMap[anchor->getId()] = vAnchor;

  if (kDebugTracking) {
    std::string nativeId =
        vAnchor->getAnchorInternal()
            ? VROStringUtil::toString64(vAnchor->getAnchorInternal()->getId())
            : "null";
    pinfo("Added new new anchor [%s -- %s]", nativeId.c_str(),
          anchor->getId().c_str());
  }

  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (delegate) {
    delegate->anchorWasDetected(anchor);
  }
  _anchors.push_back(vAnchor);
}

void VROARSessionARCore::removeAnchor(std::shared_ptr<VROARAnchor> anchor) {
  if (kDebugTracking) {
    pinfo("Removing anchor: anchor count %d, native anchor map size %d",
          (int)_anchors.size(), (int)_nativeAnchorMap.size());
  }
  _anchors.erase(
      std::remove_if(_anchors.begin(), _anchors.end(),
                     [anchor](std::shared_ptr<VROARAnchor> candidate) {
                       return candidate == anchor;
                     }),
      _anchors.end());

  for (auto it = _nativeAnchorMap.begin(); it != _nativeAnchorMap.end();) {
    if (it->second == anchor) {
      it = _nativeAnchorMap.erase(it);
    } else {
      ++it;
    }
  }
  if (kDebugTracking) {
    pinfo("   Anchor count after %d, native anchor map size after %d",
          (int)_anchors.size(), (int)_nativeAnchorMap.size());
  }

  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (delegate) {
    delegate->anchorWasRemoved(anchor);
  }
}

void VROARSessionARCore::updateAnchor(std::shared_ptr<VROARAnchor> anchor) {
  std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
  if (delegate) {
    delegate->anchorWillUpdate(anchor);
  }
  anchor->updateNodeTransform();
  if (delegate) {
    delegate->anchorDidUpdate(anchor);
  }
}

void VROARSessionARCore::hostCloudAnchor(
    std::shared_ptr<VROARAnchor> anchor,
    int ttlDays,
    std::function<void(std::shared_ptr<VROARAnchor>)> onSuccess,
    std::function<void(std::string error)> onFailure) {

  // ReactVision path — bypasses ARCore cloud anchors entirely
  if (_cloudAnchorProviderRV) {
    if (!rvHasCredentials()) {
      // Before the request, not after it: a provider built on a session that
      // has since been cleared would send it unauthenticated.
      if (onFailure) onFailure(std::string(VROReactVisionAuth::kNoCredentialsError) + "|ErrorNotAuthorized");
      return;
    }
    _cloudAnchorProviderRV->hostCloudAnchor(anchor, ttlDays, onSuccess, onFailure);
    return;
  }

  if (_cloudAnchorMode == arcore::CloudAnchorMode::Disabled) {
    // Answered, not dropped: a silent return leaves the caller's promise open.
    if (onFailure) onFailure("Cloud anchors are disabled: set cloudAnchorProvider, and the API key for reactvision");
    return;
  }
  _cloudAnchorProvider->hostCloudAnchor(anchor, ttlDays, onSuccess, onFailure);
}

bool VROARSessionARCore::getCloudAnchorStatus(std::string &message, float &progress) {
#if RVCCA_AVAILABLE
  if (!_cloudAnchorProviderRV) return false;
  auto provider = _cloudAnchorProviderRV->getProvider();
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

void VROARSessionARCore::resolveCloudAnchor(
    std::string cloudAnchorId,
    std::function<void(std::shared_ptr<VROARAnchor> anchor)> onSuccess,
    std::function<void(std::string error)> onFailure) {

  // ReactVision path — bypasses ARCore cloud anchors entirely
  if (_cloudAnchorProviderRV) {
    if (!rvHasCredentials()) {
      // Before the request, not after it: a provider built on a session that
      // has since been cleared would send it unauthenticated.
      if (onFailure) onFailure(std::string(VROReactVisionAuth::kNoCredentialsError) + "|ErrorNotAuthorized");
      return;
    }
    std::weak_ptr<VROARSessionARCore> session_w = shared_from_this();
    _cloudAnchorProviderRV->resolveCloudAnchor(cloudAnchorId,
        [session_w, onSuccess](std::shared_ptr<VROARAnchor> resolved) {
          VROPlatformDispatchAsyncRenderer([session_w, onSuccess, resolved] {
            std::shared_ptr<VROARSessionARCore> session = session_w.lock();
            std::shared_ptr<VROARAnchor> tracked = session ? session->trackResolvedAnchor(resolved) : nullptr;
            onSuccess(tracked ? tracked : resolved);
          });
        },
        onFailure);
    return;
  }

  if (_cloudAnchorMode == arcore::CloudAnchorMode::Disabled) {
    // Answered, not dropped: a silent return leaves the caller's promise open.
    if (onFailure) onFailure("Cloud anchors are disabled: set cloudAnchorProvider, and the API key for reactvision");
    return;
  }
  _cloudAnchorProvider->resolveCloudAnchor(cloudAnchorId, onSuccess, onFailure);
}

// A ReactVision resolve is a pose computed once, in world coordinates. Left as plain
// coordinates it stays put when ARCore later shifts its world (a relocalisation, a
// map merge), so content placed from it ends up somewhere else in the room. Held by
// an ARCore anchor it moves with those corrections, as the arcore provider's own
// resolved anchors do, and it reaches the scene's anchor callbacks, so a node can
// attach to it by id. Null when ARCore cannot make an anchor (tracking limited).
std::shared_ptr<VROARAnchor> VROARSessionARCore::trackResolvedAnchor(std::shared_ptr<VROARAnchor> resolved) {
  if (!_session || !resolved) {
    return nullptr;
  }
  VROMatrix4f transform = resolved->getTransform();
  VROVector3f position = transform.extractTranslation();
  VROQuaternion rotation = transform.extractRotation(transform.extractScale());
  arcore::Pose *pose = _session->createPose(position.x, position.y, position.z,
                                            rotation.X, rotation.Y, rotation.Z, rotation.W);
  std::shared_ptr<arcore::Anchor> anchor_arc = std::shared_ptr<arcore::Anchor>(_session->acquireNewAnchor(pose));
  delete (pose);
  if (!anchor_arc) {
    pinfo("Resolved cloud anchor [%s] left at fixed coordinates: ARCore could not create an anchor",
          resolved->getCloudAnchorId().c_str());
    return nullptr;
  }

  std::string key = VROStringUtil::toString64(anchor_arc->getId());
  std::shared_ptr<VROARAnchorARCore> anchor =
      std::make_shared<VROARAnchorARCore>(key, anchor_arc, nullptr, shared_from_this());
  anchor->sync();
  anchor->setCloudAnchorId(resolved->getCloudAnchorId());
  addAnchor(anchor);
  return anchor;
}

#pragma mark - AR Frames

std::shared_ptr<VROTexture> VROARSessionARCore::getCameraBackgroundTexture() {
  return _background;
}

std::unique_ptr<VROARFrame> &VROARSessionARCore::updateFrame() {
  restartStalledDepth();
  _session->update(_frame);
  _currentFrame =
      std::make_unique<VROARFrameARCore>(_frame, _viewport, shared_from_this());

  VROARFrameARCore *arFrame = (VROARFrameARCore *)_currentFrame.get();
  arFrame->setDriver(_driver.lock());
  processUpdatedAnchors(arFrame);
  checkDepthStall(updateDepthTexture());
  if (isSemanticModeEnabled()) {
      updateSemanticTexture();
  }
  updateCaptureConditions(arFrame);
  if (_recordingStatus == VROARRecordingStatus::Recording && _recordingJavaCallback) {
      recordFrameForRecording(arFrame);
  }

  return _currentFrame;
}

std::unique_ptr<VROARFrame> &VROARSessionARCore::getLastFrame() {
  return _currentFrame;
}

#pragma mark - Internal Methods

std::shared_ptr<VROARAnchor>
VROARSessionARCore::getAnchorWithId(std::string anchorId) {
  auto it = _nativeAnchorMap.find(anchorId);
  if (it != _nativeAnchorMap.end()) {
    return it->second;
  } else {
    return nullptr;
  }
}

std::shared_ptr<VROARAnchor>
VROARSessionARCore::getAnchorForNative(arcore::Anchor *anchor) {
  std::string key = VROStringUtil::toString(anchor->getHashCode());
  auto it = _nativeAnchorMap.find(key);
  if (it != _nativeAnchorMap.end()) {
    return it->second;
  } else {
    return nullptr;
  }
}

/*
 This method does most of the ARCore processing. ARCore consists of two
 concepts: trackable and anchor. Trackables are detected real-world objects,
 like horizontal and vertical planes, or image targets. Anchors are virtual
 objects that are attached to the real world, either relative to a trackable,
 relative to an AR hit result, or relative to an arbitrary position.

 Unlike ARCore, Viro (and ARKit) merge these concepts together: trackables *are*
 anchors. In order to bridge this conceptual difference with ARCore, this method
 will create one ARCore anchor for every ARCore trackable found. It will attach
 that anchor to the trackable with the trackable's center pose.

 We then create a Viro object to correspond to each of these: a
 VROARAnchorARCore to correspond to the anchor we created for the trackable, and
 another VROARAnchor subclass to correspond to the trackable itself. For
 example, for planes:

 1. ARCore detects a new arcore::Plane
 2. We create an arcore::Anchor attached to the plane (via
 arcore::Plane->acquireAnchor)
 3. We create Viro object VROARAnchorARCore to correspond to the arcore::Anchor
 4. We create Viro object VROARAnchorPlane to correspond to the arcore::Plane
 5. We associate the VROARAnchorARCore to the VROARAnchorPlane via
 VRORAAnchorARCore->setTrackable()
 6. We place the VROARAnchorARCore in the _nativeAnchorMap and the _anchors list

 One point of confusion is that both anchors and trackables have their own
 transformation matrix. We use the anchor transformation matrix when determining
 how to place the ARNodes that we generate for each created Anchor. This is for
 compatibility with cloud anchors: the devices receiving the content will only
 have the anchor transformation.

 All anchors found here are placed in the _nativeAnchorMap. We only place the
 top-level anchor in the map. We do not place the trackable anchors themselves
 in the map. For each type of anchor we use a different key:

 1. For anchors without a trackable, we key by the anchor's ID.
 2. For plane trackables, we key by the anchor's ID *and* by the trackable's
 pointer address. Inserting keys for both the anchor and the trackable ensures
 that we don't treat the anchor we've created for the trackable as a brand new
 anchor during the next processUpdatedAnchors call.
 3. For image trackables, key by the anchor's ID *and* the image's name. Note
 that keying by the image's name has the effect of ensuring we only recognize
 *one* image of a type at a time.

 Finally, all anchors found are also placed in the _anchors list. As with the
 _nativeAnchorMap, we only place top-level anchors here (not the trackable
 anchors).
 */
void VROARSessionARCore::processUpdatedAnchors(VROARFrameARCore *frameAR) {
  std::shared_ptr<VROARSessionARCore> session = shared_from_this();
  arcore::Frame *frame = frameAR->getFrameInternal();

  arcore::AnchorList *anchorList = _session->createAnchorList();
  frame->getUpdatedAnchors(anchorList);
  int anchorsSize = anchorList->size();

  // Find all new and updated anchors, update/create new ones and notify this
  // class. The anchors in this list are *both* those that are tied to
  // trackables (managed anchors) and those that were created at arbitrary world
  // positions or in response to hit tests (manual anchors). However, we only
  // process manual anchors here. Anchors with trackables are processed
  // afterward as the trackables themselves are updated.
  for (int i = 0; i < anchorsSize; i++) {
    std::shared_ptr<arcore::Anchor> anchor =
        std::shared_ptr<arcore::Anchor>(anchorList->acquireItem(i));
    std::string key = VROStringUtil::toString64(anchor->getId());
    auto it = _nativeAnchorMap.find(key);

    // Previously found anchor: update
    if (it != _nativeAnchorMap.end()) {
      std::shared_ptr<VROARAnchorARCore> vAnchor = it->second;

      // Only update manual anchors. If the anchor has a trackable, do not
      // process it (it will be processed with its associated trackable below)
      if (!vAnchor->isManaged()) {
        passert(anchor->getId() == vAnchor->getAnchorInternal()->getId());
        vAnchor->sync();
        updateAnchor(vAnchor);
      } else {
        // If the anchor is managed by a VROGeospatialAnchor (which is not an ARCore trackable),
        // we need to manually sync it here.
        std::shared_ptr<VROGeospatialAnchor> geoAnchor = std::dynamic_pointer_cast<VROGeospatialAnchor>(vAnchor->getTrackable());
        if (geoAnchor) {
            vAnchor->sync();
            geoAnchor->updateFromGeospatialTransform(vAnchor->getTransform());
            updateAnchor(geoAnchor);
        }
      }

      // New or removed anchor.
    } else {
      arcore::TrackingState trackingState = anchor->getTrackingState();

      // We have a new anchor detected by ARCore that isn't tied to a trackable.
      // ARCore will never magically create an anchor that isn't tied to a
      // trackable, except when acquiring new cloud anchors to host.
      //
      // Note we ignore anchors that are NotTracking, as this is just ARCore
      // telling us that a managed anchor has been removed in the last frame.
      if (trackingState != arcore::TrackingState::NotTracking) {
        pinfo("Detected new anchor with no association (may be cloud anchor) "
              "[%p]",
              key.c_str());
      }
    }
  }

  arcore::TrackableList *planeList = _session->createTrackableList();
  frame->getUpdatedTrackables(planeList, arcore::TrackableType::Plane);
  int planeSize = planeList->size();

  // Find all new and updated planes and process them. For new planes we will
  // create a corresponding anchor. For updated planes we will update the planes
  // and the anchor. Finally, we remove subsumed planes.
  for (int i = 0; i < planeSize; i++) {
    arcore::Trackable *trackable = planeList->acquireItem(i);
    arcore::Plane *plane = (arcore::Plane *)trackable;
    arcore::Plane *subsumingPlane = plane->acquireSubsumedBy();

    arcore::TrackingState state = trackable->getTrackingState();
    bool currentPlaneIsTracked = (state == arcore::TrackingState::Tracking);

    // ARCore doesn't use ID for planes, but rather they simply return the same
    // object, so the hashcodes (which in this case are pointer addresses)
    // should be reliable
    std::string key = getKeyForTrackable(plane);

    // The plane was *NOT* subsumed by a new plane and is still tracking:
    // either add or update it
    if (subsumingPlane == NULL && currentPlaneIsTracked) {
      auto it = _nativeAnchorMap.find(key);

      // The plane is old: update it
      if (it != _nativeAnchorMap.end()) {
        std::shared_ptr<VROARAnchorARCore> vAnchor = it->second;

        if (vAnchor) {
          std::shared_ptr<VROARPlaneAnchor> vPlane =
              std::dynamic_pointer_cast<VROARPlaneAnchor>(
                  vAnchor->getTrackable());

          // ATOMIC UPDATE: Sync plane data and anchor transform together
          // to ensure they're never out of sync
          syncPlaneWithARCore(vPlane, plane, false); // Updates plane properties
          vAnchor->setTransform(vPlane->getTransform()); // No ARCore anchor to sync from

          // Immediately propagate to application - no delay
          // This ensures the app sees consistent plane data + transform
          updateAnchor(vAnchor);
        } else {
          pwarn("Anchor processing error: expected to find a plane");
        }

        // The plane is new: add it
      } else {
        pinfo("Detected new anchor tied to plane");

        std::shared_ptr<VROARPlaneAnchor> vPlane =
            std::make_shared<VROARPlaneAnchor>();
        syncPlaneWithARCore(vPlane, plane, true);

        // Filter out small planes (likely artifacts/noise)
        VROVector3f extent = vPlane->getExtent();
        float maxExtent = std::max(extent.x, extent.z);

        if (maxExtent < kMinPlaneExtent) {
          pinfo("Filtering out small plane (extent: %.3f x %.3f, threshold: %.3f)",
                extent.x, extent.z, kMinPlaneExtent);
          delete (trackable);
          continue;
        }

        // No arcore::Anchor for the plane: syncPlaneWithARCore() keeps the anchor on
        // the surface, and two poses for one plane would fight.
        std::shared_ptr<VROARAnchorARCore> vAnchor =
            std::make_shared<VROARAnchorARCore>(key, nullptr, vPlane, session);

        // Explicitly set the transform from the plane (since sync() won't do it
        // for null anchors)
        vAnchor->setTransform(vPlane->getTransform());

        addAnchor(vAnchor);
      }

      // Paused (ARCore lost tracking for a moment): keep the plane as it was. ARCore
      // resumes a paused plane, so removing it made every plane vanish and come back on
      // each brief tracking drop. Only a subsumed or stopped plane is removed.
    } else if (subsumingPlane == NULL && state == arcore::TrackingState::Paused) {

      // The plane has been subsumed or has stopped tracking: remove it
    } else {
      auto it = _nativeAnchorMap.find(key);
      if (it != _nativeAnchorMap.end()) {
        if (subsumingPlane) {
          pinfo("Plane %s subsumed: removing", key.c_str());
        } else {
          pinfo("Plane %s no longer tracked: removing", key.c_str());
        }

        std::shared_ptr<VROARAnchorARCore> vAnchor = it->second;
        if (vAnchor) {
          removeAnchor(vAnchor);
        }
      }
      delete (subsumingPlane);
    }
    delete (trackable);
  }

  // Process updated/new images if the tracking implementation is ARCore. This
  // process is virtually identical to how we handle planes above.
  if (getImageTrackingImpl() == VROImageTrackingImpl::ARCore) {

    arcore::TrackableList *imageList = _session->createTrackableList();
    frame->getUpdatedTrackables(imageList, arcore::TrackableType::Image);
    int imageSize = imageList->size();
    for (int i = 0; i < imageSize; i++) {
      arcore::Trackable *trackable = imageList->acquireItem(i);
      arcore::AugmentedImage *image = (arcore::AugmentedImage *)trackable;

      // The name of the image is used for image anchors. This enforces the
      // condition that we only detect each image once
      std::string key = getKeyForTrackable(image);

      arcore::TrackingMethod arTrackingMethod = image->getTrackingMethod();
      VROARImageTrackingMethod trackingMethod =
          VROARImageTrackingMethod::NotTracking;
      if (arTrackingMethod == arcore::TrackingMethod::Tracking) {
        trackingMethod = VROARImageTrackingMethod::Tracking;
      } else if (arTrackingMethod == arcore::TrackingMethod::LastKnownPose) {
        trackingMethod = VROARImageTrackingMethod::LastKnownPose;
      }

      bool imageIsTracked =
          (trackable->getTrackingState() == arcore::TrackingState::Tracking);
      if (imageIsTracked) {
        auto it = _nativeAnchorMap.find(key);

        // Old image tracking target: update tracking method and imageAnchor pose.
        // Position sync for the scene node is handled by the per-frame sync loop below,
        // which ensures updates happen every frame regardless of getUpdatedTrackables.
        if (it != _nativeAnchorMap.end()) {
          std::shared_ptr<VROARAnchorARCore> vAnchor = it->second;
          std::shared_ptr<VROARImageAnchor> imageAnchor =
              std::dynamic_pointer_cast<VROARImageAnchor>(
                  vAnchor->getTrackable());

          if (imageAnchor) {
            imageAnchor->setTrackingMethod(trackingMethod);
            syncImageAnchorWithARCore(imageAnchor, image);
          } else {
            pwarn("Anchor processing error: expected to find an image anchor");
          }

          // New image tracking target: add it
        } else {
          std::shared_ptr<VROARImageTargetAndroid> target;

          bool haveFoundTarget = false;
          // first, loop over all targets to see if the target matches the found
          // ImageAnchor
          for (int j = 0; j < _imageTargets.size(); j++) {
            target = std::dynamic_pointer_cast<VROARImageTargetAndroid>(
                _imageTargets[j]);
            if (key == target->getId()) {
              haveFoundTarget = true;
              // break out of the loop since we found a target id that matches
              // the key
              break;
            }
          }
          // No target found means that the AR system found an ImageAnchor w/o
          // us knowing the target, this probably means that it was loaded from
          // an ARImageDatabase, so lets create a new target
          if (!haveFoundTarget) {
            target = std::make_shared<VROARImageTargetAndroid>(key);
          }

          std::shared_ptr<VROARImageAnchor> vImage =
              std::make_shared<VROARImageAnchor>(target, trackingMethod);
          syncImageAnchorWithARCore(vImage, image);

          // Create a new anchor to correspond with the found image
          arcore::Pose *pose = _session->createPose();
          image->getCenterPose(pose);

          std::shared_ptr<arcore::Anchor> anchor =
              std::shared_ptr<arcore::Anchor>(image->acquireAnchor(pose));
          if (anchor) {
            std::shared_ptr<VROARAnchorARCore> vAnchor =
                std::make_shared<VROARAnchorARCore>(key, anchor, vImage,
                                                    session);
            vAnchor->sync();
            addAnchor(vAnchor);
          } else {
            pinfo("Failed to create anchor for trackable image target: will "
                  "try again later");
          }
          delete (pose);
        }
        // The image is no longer being tracked: remove it
      } else {
        auto it = _nativeAnchorMap.find(key);
        if (it != _nativeAnchorMap.end()) {
          pinfo("Image target [%s] has lost tracking, removing", key.c_str());

          std::shared_ptr<VROARAnchorARCore> vAnchor = it->second;
          if (vAnchor) {
            removeAnchor(vAnchor);
          }
        }
      }
    }
    delete (imageList);

    // Per-frame position sync for all active image anchors.
    //
    // ARCore updates the ArAnchor pose on every ArSession_update() for anchors attached to
    // trackables — regardless of whether the image appears in getUpdatedTrackables() that
    // frame. By syncing here we guarantee the scene node is always at the current world-space
    // pose of the image, not just on frames where ARCore happens to report the trackable as
    // "updated".
    for (auto& entry : _nativeAnchorMap) {
      std::shared_ptr<VROARAnchorARCore> vAnchor = entry.second;
      if (!vAnchor || !vAnchor->isManaged() || !vAnchor->getARNode()) {
        continue;
      }
      std::shared_ptr<VROARImageAnchor> imageAnchor =
          std::dynamic_pointer_cast<VROARImageAnchor>(vAnchor->getTrackable());
      if (!imageAnchor) {
        continue;
      }
      vAnchor->sync();
      updateAnchor(vAnchor);
    }
  }

  delete (anchorList);
  delete (planeList);
}

std::string
VROARSessionARCore::getKeyForTrackable(arcore::Trackable *trackable) {
  arcore::TrackableType type = trackable->getType();
  if (type == arcore::TrackableType::Plane) {
    arcore::Plane *plane = (arcore::Plane *)trackable;
    return VROStringUtil::toString(plane->getHashCode());
  } else if (type == arcore::TrackableType::Image) {
    arcore::AugmentedImage *image = (arcore::AugmentedImage *)trackable;
    return std::string(image->getName());
  } else {
    pwarn("Attempting to get key for invalid trackable type");
    return "";
  }
}

std::shared_ptr<VROARAnchorARCore>
VROARSessionARCore::getAnchorForTrackable(arcore::Trackable *trackable) {
  std::string key = getKeyForTrackable(trackable);
  if (key.empty()) {
    return nullptr;
  }
  auto it = _nativeAnchorMap.find(key);
  if (it == _nativeAnchorMap.end()) {
    return nullptr;
  }
  return it->second;
}

// The pose moved the shortest way onto the surface `surface` lies in (its Y axis is the normal):
// lifted onto it and tilted with it, without sliding or turning on it.
static VROMatrix4f movedOntoSurface(const VROMatrix4f &pose, const VROMatrix4f &surface) {
  const VROVector3f normal = VROVector3f(surface[4], surface[5], surface[6]).normalize();
  const VROVector3f oldX(pose[0], pose[1], pose[2]);
  const VROVector3f x = (oldX - normal * oldX.dot(normal)).normalize();
  const VROVector3f z = x.cross(normal);
  VROVector3f origin = pose.extractTranslation();
  origin -= normal * (origin - surface.extractTranslation()).dot(normal);

  const float m[16] = { x.x, x.y, x.z, 0, normal.x, normal.y, normal.z, 0,
                        z.x, z.y, z.z, 0, origin.x, origin.y, origin.z, 1 };
  return VROMatrix4f(m);
}

void VROARSessionARCore::syncPlaneWithARCore(
    std::shared_ptr<VROARPlaneAnchor> plane, arcore::Plane *planeAR, bool isNew) {
  arcore::Pose *centerPose = _session->createPose();
  planeAR->getCenterPose(centerPose);

  float transformMtx[16];
  centerPose->toMatrix(transformMtx);

  delete (centerPose);

  // ARCore's center slides along the surface and turns on it as the plane grows, by a metre and
  // more. The anchor does not, or everything attached to it would go along: it follows only the
  // surface's height and tilt, and the center, extent and boundary are relative to it, as on iOS.
  const VROMatrix4f center(transformMtx);
  const VROMatrix4f transform = isNew ? center : movedOntoSurface(plane->getTransform(), center);
  const VROMatrix4f centerToAnchor = transform.invert().multiply(center);
  plane->setTransform(transform);

  // Update alignment directly from ARCore
  switch (planeAR->getPlaneType()) {
  case arcore::PlaneType::HorizontalUpward:
    plane->setAlignment(VROARPlaneAlignment::HorizontalUpward);
    break;
  case arcore::PlaneType::HorizontalDownward:
    plane->setAlignment(VROARPlaneAlignment::HorizontalDownward);
    break;
  case arcore::PlaneType::Vertical:
    plane->setAlignment(VROARPlaneAlignment::Vertical);
    break;
  default:
    plane->setAlignment(VROARPlaneAlignment::Horizontal);
  }

  // ARCore gives the polygon as X, Z pairs around the center
  std::vector<VROVector3f> boundaryVertices;
  float *polygonArray = planeAR->getPolygon();
  int polygonArraySize = planeAR->getPolygonSize();

  if (polygonArraySize > 0) {
    boundaryVertices.reserve(polygonArraySize / 2);
    for (int i = 0; i < polygonArraySize; i = i + 2) {
      VROVector3f vertex = centerToAnchor.multiply(VROVector3f(polygonArray[i], 0, polygonArray[i + 1]));
      vertex.y = 0;
      boundaryVertices.push_back(vertex);
    }

    delete[] polygonArray;
  }

  const float sideX = planeAR->getExtentX(), sideZ = planeAR->getExtentZ();
  plane->setSides(std::max(sideX, sideZ), std::min(sideX, sideZ));

  // The rectangle around the plane along the anchor's axes, which ARCore's extent is not once
  // its center has turned
  std::vector<VROVector3f> corners = boundaryVertices;
  if (corners.empty()) {
    const float halfX = sideX / 2, halfZ = sideZ / 2;
    for (int i = 0; i < 4; i++) {
      corners.push_back(centerToAnchor.multiply(VROVector3f(i & 1 ? halfX : -halfX, 0, i & 2 ? halfZ : -halfZ)));
    }
  }
  VROVector3f low = corners[0], high = corners[0];
  for (const VROVector3f &corner : corners) {
    low.x = std::min(low.x, corner.x);   low.z = std::min(low.z, corner.z);
    high.x = std::max(high.x, corner.x); high.z = std::max(high.z, corner.z);
  }
  plane->setCenter(VROVector3f((low.x + high.x) / 2, 0, (low.z + high.z) / 2));
  plane->setExtent(VROVector3f(high.x - low.x, 0, high.z - low.z));
  plane->setBoundaryVertices(std::move(boundaryVertices));

  // Infer basic plane classification from PlaneType
  // Note: ARCore's semantic labels are not exposed in this API wrapper,
  // so we use heuristics based on plane orientation
  VROARPlaneClassification classification = VROARPlaneClassification::Unknown;
  switch (planeAR->getPlaneType()) {
  case arcore::PlaneType::HorizontalUpward:
    // Upward-facing horizontal planes are typically floors/ground
    classification = VROARPlaneClassification::Floor;
    break;
  case arcore::PlaneType::HorizontalDownward:
    // Downward-facing horizontal planes are typically ceilings
    classification = VROARPlaneClassification::Ceiling;
    break;
  case arcore::PlaneType::Vertical:
    // Vertical planes are typically walls (could also be doors/windows but we
    // can't distinguish)
    classification = VROARPlaneClassification::Wall;
    break;
  default:
    classification = VROARPlaneClassification::Unknown;
    break;
  }
  plane->setClassification(classification);

  // Record that an update occurred (for diagnostics)
  plane->recordUpdate(true);
}

void VROARSessionARCore::syncImageAnchorWithARCore(
    std::shared_ptr<VROARImageAnchor> imageAnchor,
    arcore::AugmentedImage *imageAR) {
  arcore::Pose *pose = _session->createPose();
  imageAR->getCenterPose(pose);

  float newTransformMtx[16];
  pose->toMatrix(newTransformMtx);
  VROMatrix4f newTransform(newTransformMtx);
  imageAnchor->setTransform(newTransform);

  delete (pose);
}

uint8_t *VROARSessionARCore::getRotatedCameraImageData(int size) {
  if (_rotatedImageData == nullptr || _rotatedImageDataLength != size) {
    free(_rotatedImageData);
    _rotatedImageData = (uint8_t *)malloc(size);
    _rotatedImageDataLength = size;
  }
  return _rotatedImageData;
}

#pragma mark - Occlusion Support

void VROARSessionARCore::setOcclusionMode(VROOcclusionMode mode) {
  // Call base class to store the mode
  VROARSession::setOcclusionMode(mode);

  // Update ARCore depth mode based on occlusion mode
  arcore::DepthMode newDepthMode;
  switch (mode) {
    case VROOcclusionMode::DepthBased:
    case VROOcclusionMode::PeopleOnly:
    case VROOcclusionMode::DepthOnly:
      // Enable automatic depth for occlusion or depth-only mode
      newDepthMode = arcore::DepthMode::Automatic;
      break;
    case VROOcclusionMode::Disabled:
    default:
      // Keep depth active if world mesh or depth capture still needs it
      newDepthMode = (_worldMeshDepthNeeded || isDepthCaptureEnabled())
          ? arcore::DepthMode::Automatic
          : arcore::DepthMode::Disabled;
      break;
  }

  if (newDepthMode != _depthMode) {
    _depthMode = newDepthMode;

    // Only update config if session is ready
    if (_session != nullptr) {
      updateARCoreConfig();
      pinfo("VROARSessionARCore: Occlusion mode set to %d, depth mode set to %d",
            (int)mode, (int)_depthMode);
    } else {
      pinfo("VROARSessionARCore: Occlusion mode will be applied when session is ready (mode=%d, depth=%d)",
            (int)mode, (int)_depthMode);
    }
  }
}

bool VROARSessionARCore::isOcclusionSupported() const {
  if (_session == nullptr) {
    return false;
  }
  // Check if automatic depth mode is supported
  return _session->isDepthModeSupported(arcore::DepthMode::Automatic);
}

bool VROARSessionARCore::isOcclusionModeSupported(VROOcclusionMode mode) const {
  if (_session == nullptr) {
    return mode == VROOcclusionMode::Disabled;
  }

  switch (mode) {
    case VROOcclusionMode::Disabled:
      return true;
    case VROOcclusionMode::DepthBased:
    case VROOcclusionMode::DepthOnly:
      return _session->isDepthModeSupported(arcore::DepthMode::Automatic);
    case VROOcclusionMode::PeopleOnly:
      // People-only occlusion requires both depth and semantic segmentation
      return _session->isDepthModeSupported(arcore::DepthMode::Automatic) &&
             _session->isSemanticModeSupported(arcore::SemanticMode::Enabled);
    default:
      return false;
  }
}

arcore::DepthMode VROARSessionARCore::computeNeededDepthMode() const {
  bool occlusionNeedsDepth = (getOcclusionMode() != VROOcclusionMode::Disabled);
  return (_worldMeshDepthNeeded || occlusionNeedsDepth || isDepthCaptureEnabled())
      ? arcore::DepthMode::Automatic
      : arcore::DepthMode::Disabled;
}

void VROARSessionARCore::setFrontCameraEnabled(bool enabled) {
    _frontCameraEnabled = enabled;
    if (_session != nullptr) {
        // selectCameraConfig must be called while paused — handled inside updateARCoreConfig().
        updateARCoreConfig();
        pinfo("VROARSessionARCore: front camera (augmented face) %s",
              enabled ? "enabled" : "disabled");
    }
}

void VROARSessionARCore::onWorldMeshEnabled(bool enabled) {
  _worldMeshDepthNeeded = enabled;
  arcore::DepthMode needed = computeNeededDepthMode();
  if (needed != _depthMode) {
    _depthMode = needed;
    if (_session != nullptr) {
      updateARCoreConfig();
      pinfo("VROARSessionARCore: world mesh %s, depth mode set to %d",
            enabled ? "enabled" : "disabled", (int)_depthMode);
    }
  }
}

void VROARSessionARCore::setDepthCaptureEnabled(bool enabled) {
  VROARSession::setDepthCaptureEnabled(enabled);
  arcore::DepthMode needed = computeNeededDepthMode();
  if (needed != _depthMode) {
    _depthMode = needed;
    if (_session != nullptr) {
      updateARCoreConfig();
      pinfo("VROARSessionARCore: depth capture %s, depth mode set to %d",
            enabled ? "enabled" : "disabled", (int)_depthMode);
    }
  }
}

void VROARSessionARCore::collectPlaneMeshData(
    std::vector<VROVector3f>& outVertices,
    std::vector<int>& outIndices) const {

  for (const auto& kv : _nativeAnchorMap) {
    std::shared_ptr<VROARPlaneAnchor> planeAnchor =
        std::dynamic_pointer_cast<VROARPlaneAnchor>(kv.second->getTrackable());
    if (!planeAnchor) {
      continue;
    }

    const std::vector<VROVector3f>& boundary = planeAnchor->getBoundaryVertices();
    if (boundary.size() < 3) {
      continue;
    }

    VROMatrix4f transform = planeAnchor->getTransform();
    int baseIndex = (int)outVertices.size();

    for (const VROVector3f& v : boundary) {
      outVertices.push_back(transform.multiply(v));
    }

    // Fan triangulation from first vertex
    for (int i = 1; i + 1 < (int)boundary.size(); ++i) {
      outIndices.push_back(baseIndex);
      outIndices.push_back(baseIndex + i);
      outIndices.push_back(baseIndex + i + 1);
    }
  }
}

#pragma mark - Geospatial API

bool VROARSessionARCore::isGeospatialModeSupported() const {
    if (!_session) return false;
    return _session->isGeospatialModeSupported(arcore::GeospatialMode::Enabled);
}

void VROARSessionARCore::setGeospatialModeEnabled(bool enabled) {
    if (!_session) return;

    arcore::GeospatialMode newMode = enabled ? arcore::GeospatialMode::Enabled : arcore::GeospatialMode::Disabled;

    // Avoid unnecessary reconfiguration if mode hasn't changed
    // This prevents VIO reset loops when setGeospatialModeEnabled is called repeatedly
    if (_geospatialMode == newMode) {
        return;
    }

    _geospatialMode = newMode;
    updateARCoreConfig();
}

void VROARSessionARCore::setGeospatialAnchorProvider(VROGeospatialAnchorProvider provider) {
    VROARSession::setGeospatialAnchorProvider(provider);

    if (provider == VROGeospatialAnchorProvider::ReactVision) {
        // ReactVision has no ARCore dependency — no VPS, no ARCore session config.
        // GPS→AR placement uses createLocalGPSAnchor; backend persistence via createAnchor.
        // _geospatialProviderRV is initialized in setReactVisionConfig().
        if (!_geospatialProviderRV) {
            pwarn("VROARSessionARCore: ReactVision geospatial not ready — "
                  "setReactVisionConfig() must be called first.");
        }
        return;
    } else {
        // Switching away from ReactVision — tear down the provider
#if RVCCA_AVAILABLE
        _geospatialProviderRV.reset();
#endif
    }
}

VROEarthTrackingState VROARSessionARCore::getEarthTrackingState() const {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        if (!_geospatialProviderRV) {
            return VROEarthTrackingState::Stopped;
        }
        // WS-D: mirrors the iOS fix — Tracking requires a GPS fix within the
        // accuracy threshold, not just the provider existing.
        bool accurate = _lastKnownGPSPose.isValid() &&
                        _lastKnownGPSPose.horizontalAccuracy > 0 &&
                        _lastKnownGPSPose.horizontalAccuracy < kVROGeospatialAccuracyThresholdMeters;
        return accurate ? VROEarthTrackingState::Enabled
                        : VROEarthTrackingState::Localizing;
    }
#endif
    if (!_session) return VROEarthTrackingState::Stopped;

    arcore::TrackingState state = _session->getEarthTrackingState();
    switch (state) {
        case arcore::TrackingState::Tracking:
            return VROEarthTrackingState::Enabled;
        case arcore::TrackingState::Paused:
            return VROEarthTrackingState::Paused;
        case arcore::TrackingState::Stopped:
        default:
            return VROEarthTrackingState::Stopped;
    }
}

VROGeospatialPose VROARSessionARCore::getCameraGeospatialPose() const {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        return _lastKnownGPSPose;
    }
#endif
    VROGeospatialPose result;
    if (!_session) return result;

    arcore::GeospatialPoseData poseData;
    if (_session->getCameraGeospatialPose(&poseData)) {
        result.latitude              = poseData.latitude;
        result.longitude             = poseData.longitude;
        result.altitude              = poseData.altitude;
        result.heading               = poseData.heading;
        result.horizontalAccuracy    = poseData.horizontalAccuracy;
        result.verticalAccuracy      = poseData.verticalAccuracy;
        result.orientationYawAccuracy = poseData.orientationYawAccuracy;
        result.quaternion            = VROQuaternion(poseData.quaternion[0],
                                                     poseData.quaternion[1],
                                                     poseData.quaternion[2],
                                                     poseData.quaternion[3]);
    }
    return result;
}

void VROARSessionARCore::setLastKnownLocation(double lat, double lng, double alt,
                                              double horizAcc, double vertAcc,
                                              double heading, double headingAcc) {
    std::lock_guard<std::mutex> lk(_gpsPoseMutex);
    // A new fix is a new position. Callers also push here on every compass
    // update with the same position, and those must not count as fresh fixes
    // for the recorder.
    bool newPosition = lat != _lastKnownGPSPose.latitude ||
                       lng != _lastKnownGPSPose.longitude ||
                       alt != _lastKnownGPSPose.altitude ||
                       horizAcc != _lastKnownGPSPose.horizontalAccuracy;
    _lastKnownGPSPose.latitude           = lat;
    _lastKnownGPSPose.longitude          = lng;
    _lastKnownGPSPose.altitude           = alt;
    _lastKnownGPSPose.horizontalAccuracy = horizAcc;
    _lastKnownGPSPose.verticalAccuracy   = vertAcc;
    _lastKnownGPSPose.heading            = heading;
    _lastKnownGPSPose.headingAccuracy    = headingAcc;
    // Build yaw quaternion in EUS frame (rotation around Y by heading radians)
    double yaw = heading * M_PI / 180.0;
    _lastKnownGPSPose.quaternion = VROQuaternion(0.0f,
                                                 (float)std::sin(yaw / 2.0),
                                                 0.0f,
                                                 (float)std::cos(yaw / 2.0));
    if (newPosition) {
        _gpsFixSeq++;
    }
}

void VROARSessionARCore::setCameraHeading(double heading, double headingAcc) {
    std::lock_guard<std::mutex> lk(_gpsPoseMutex);
    _cameraHeading = heading;
    _cameraHeadingAccuracy = headingAcc;
}

void VROARSessionARCore::getKeyframeGeo(bool &hasGps, double &lat, double &lng,
                                        bool &hasHeading, double &heading) const {
    std::lock_guard<std::mutex> lk(_gpsPoseMutex);
    hasGps = _lastKnownGPSPose.isValid();
    lat = _lastKnownGPSPose.latitude;
    lng = _lastKnownGPSPose.longitude;
    hasHeading = _cameraHeadingAccuracy >= 0;
    heading = _cameraHeading;
}

// Improvement 3: read back the last GPS fix stored by setLastKnownLocation().
// Called from VROCloudAnchorProviderReactVision::hostCloudAnchor() to populate
// host request metadata with real coordinates.
void VROARSessionARCore::getLastKnownLocation(double& lat, double& lng, double& alt) const {
    lat = _lastKnownGPSPose.latitude;
    lng = _lastKnownGPSPose.longitude;
    alt = _lastKnownGPSPose.altitude;
}

void VROARSessionARCore::checkVPSAvailability(double latitude, double longitude,
                                              std::function<void(VROVPSAvailability)> callback) {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        // ReactVision doesn't have a VPS concept; report Available when provider is ready
        if (callback) callback(_geospatialProviderRV
                               ? VROVPSAvailability::Available
                               : VROVPSAvailability::Unknown);
        return;
    }
#endif
    if (!_session) {
        if (callback) callback(VROVPSAvailability::Unknown);
        return;
    }

    _session->checkVpsAvailability(latitude, longitude, [callback](arcore::VPSAvailability availability) {
        VROVPSAvailability result;
        switch (availability) {
            case arcore::VPSAvailability::Available:
                result = VROVPSAvailability::Available;
                break;
            case arcore::VPSAvailability::Unavailable:
                result = VROVPSAvailability::Unavailable;
                break;
            case arcore::VPSAvailability::ErrorNetwork:
                result = VROVPSAvailability::ErrorNetwork;
                break;
            case arcore::VPSAvailability::ErrorResourceExhausted:
                result = VROVPSAvailability::ErrorResourceExhausted;
                break;
            case arcore::VPSAvailability::ErrorInternal:
            case arcore::VPSAvailability::Unknown:
            default:
                result = VROVPSAvailability::Unknown;
                break;
        }
        if (callback) callback(result);
    });
}

// Create a local ARCore anchor at the GPS-computed world position using
// acquireNewAnchor. No VPS required — placed by GPS + compass + VIO.
// AR placement math is delegated to RVCCAGeospatialProvider::computeArPosition()
// (proprietary algorithm inside libreactvisioncca — not exposed in open-source virocore).
#if RVCCA_AVAILABLE
static std::shared_ptr<VROGeospatialAnchor> createLocalGPSAnchor(
    arcore::Session *session,
    const VROGeospatialPose &devicePose,
    double anchorLat, double anchorLng, double anchorAlt,
    VROGeospatialAnchorType type, VROQuaternion quaternion,
    std::shared_ptr<VROARSessionARCore> arSession,
    ReactVisionCCA::RVCCAGeospatialProvider *provider,
    std::string &outError,
    const std::string &knownId = "") {
    if (devicePose.latitude == 0.0 && devicePose.longitude == 0.0) {
        outError = "GPS position not available yet. Ensure location permissions are granted.";
        return nullptr;
    }
    auto pos = provider->computeArPosition(
        devicePose.latitude, devicePose.longitude, devicePose.altitude, devicePose.heading,
        anchorLat, anchorLng, anchorAlt);
    float arX = pos[0], arY = pos[1], arZ = pos[2];

    arcore::Pose *pose = session->createPose(arX, arY, arZ,
                                             quaternion.X, quaternion.Y, quaternion.Z, quaternion.W);
    arcore::Anchor *nativeAnchor = session->acquireNewAnchor(pose);
    delete pose;

    if (!nativeAnchor) {
        outError = "Failed to create local anchor at GPS position.";
        return nullptr;
    }
    std::shared_ptr<arcore::Anchor> anchorShared(nativeAnchor);
    std::string key = VROStringUtil::toString64(anchorShared->getId());
    std::string uuid = knownId.empty() ? generateUUID() : knownId;

    auto geoAnchor = std::make_shared<VROGeospatialAnchor>(type, anchorLat, anchorLng, anchorAlt, quaternion);
    geoAnchor->setId(uuid);
    geoAnchor->setResolveState(VROGeospatialAnchorResolveState::Success);

    // Set the AR-space transform immediately so the onSuccess callback gets the correct position.
    // (processUpdatedAnchors will keep it in sync each frame via updateFromGeospatialTransform.)
    float mtx[16];
    nativeAnchor->getTransform(mtx);
    geoAnchor->setTransform(VROMatrix4f(mtx));

    auto vAnchor = std::make_shared<VROARAnchorARCore>(uuid, anchorShared, geoAnchor, arSession);
    arSession->addAnchor(vAnchor);
    return geoAnchor;
}
#endif // RVCCA_AVAILABLE

void VROARSessionARCore::createGeospatialAnchor(double latitude, double longitude, double altitude,
                                                VROQuaternion quaternion,
                                                std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                                std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        std::string error;
        auto anchor = createLocalGPSAnchor(_session, _lastKnownGPSPose,
                                           latitude, longitude, altitude,
                                           VROGeospatialAnchorType::WGS84, quaternion,
                                           shared_from_this(), _geospatialProviderRV.get(),
                                           error);
        if (anchor) { if (onSuccess) onSuccess(anchor); }
        else         { if (onFailure) onFailure(error);  }
        return;
    }
#endif
    if (_geospatialMode == arcore::GeospatialMode::Disabled) {
        if (onFailure) onFailure("Geospatial mode is disabled");
        return;
    }

    // Native takes double lat, double lon, double alt, float* rotation (4 floats)
    float rot[4] = {quaternion.X, quaternion.Y, quaternion.Z, quaternion.W};
    
    arcore::Anchor *nativeAnchor = _session->createGeospatialAnchor(latitude, longitude, altitude, rot[0], rot[1], rot[2], rot[3]);
    
    if (nativeAnchor) {
        std::shared_ptr<arcore::Anchor> anchorShared(nativeAnchor);
        std::string key = VROStringUtil::toString64(anchorShared->getId());

        // Create VROGeospatialAnchor with the same ID as the native anchor
        std::shared_ptr<VROGeospatialAnchor> geoAnchor = std::make_shared<VROGeospatialAnchor>(
            VROGeospatialAnchorType::WGS84, latitude, longitude, altitude, quaternion);
        geoAnchor->setId(key);

        // Create VROARAnchorARCore
        // We use the geoAnchor as the "trackable" so we can retrieve it in processUpdatedAnchors
        std::shared_ptr<VROARAnchorARCore> vAnchor = std::make_shared<VROARAnchorARCore>(
            key, anchorShared, geoAnchor, shared_from_this());

        // Add to maps
        addAnchor(vAnchor);

        // Invoke callback
        if (onSuccess) onSuccess(geoAnchor);
    } else {
        if (onFailure) onFailure("Failed to create geospatial anchor");
    }
}

void VROARSessionARCore::resolveGeospatialAnchor(const std::string& platformUuid,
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
        std::weak_ptr<VROARSessionARCore> weakSelf = shared_from_this();
        _geospatialProviderRV->getAnchor(platformUuid,
            [weakSelf, devicePose, platformUuid, quaternion, onSuccess, onFailure]
            (ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialAnchorRecord> r) {
                VROPlatformDispatchAsyncRenderer([weakSelf, r, devicePose, platformUuid, quaternion, onSuccess, onFailure] {
                    auto self = weakSelf.lock();
                    if (!self) return;
                    if (!r.success) {
                        if (onFailure) onFailure(r.error.message);
                        return;
                    }
                    std::string error;
                    auto anchor = createLocalGPSAnchor(self->_session, devicePose,
                                                       r.data.lat, r.data.lng, r.data.alt,
                                                       VROGeospatialAnchorType::WGS84, quaternion,
                                                       self, self->_geospatialProviderRV.get(),
                                                       error, platformUuid);
                    if (anchor) { if (onSuccess) onSuccess(anchor); }
                    else        { if (onFailure) onFailure(error);  }
                });
            });
        return;
    }
#endif
    if (onFailure) onFailure("resolveGeospatialAnchor requires ReactVision geospatial provider");
}

void VROARSessionARCore::hostGeospatialAnchor(double latitude, double longitude, double altitude,
                                              const std::string& altitudeMode,
                                              std::function<void(std::string)> onSuccess,
                                              std::function<void(std::string)> onFailure) {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        if (!_geospatialProviderRV) {
            if (onFailure) onFailure("ReactVision geospatial provider not initialized");
            return;
        }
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

void VROARSessionARCore::createTerrainAnchor(double latitude, double longitude, double altitudeAboveTerrain,
                                             VROQuaternion quaternion,
                                             std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                             std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        // Terrain alt = device altitude + offset above terrain (approximation)
        double absoluteAlt = _lastKnownGPSPose.altitude + altitudeAboveTerrain;
        std::string error;
        auto anchor = createLocalGPSAnchor(_session, _lastKnownGPSPose,
                                           latitude, longitude, absoluteAlt,
                                           VROGeospatialAnchorType::Terrain, quaternion,
                                           shared_from_this(), _geospatialProviderRV.get(), error);
        if (anchor) { if (onSuccess) onSuccess(anchor); }
        else         { if (onFailure) onFailure(error);  }
        return;
    }
#endif
    if (_geospatialMode == arcore::GeospatialMode::Disabled) {
        if (onFailure) onFailure("Geospatial mode is disabled");
        return;
    }

    std::weak_ptr<VROARSessionARCore> weakSession = shared_from_this();

    _session->createTerrainAnchor(latitude, longitude, altitudeAboveTerrain, quaternion.X, quaternion.Y, quaternion.Z, quaternion.W,
        [weakSession, latitude, longitude, altitudeAboveTerrain, quaternion, onSuccess](arcore::Anchor *nativeAnchor) {
            VROPlatformDispatchAsyncRenderer([weakSession, latitude, longitude, altitudeAboveTerrain, quaternion, onSuccess, nativeAnchor] {
                std::shared_ptr<VROARSessionARCore> session = weakSession.lock();
                if (!session) {
                    delete nativeAnchor;
                    return;
                }

                // Create VROARAnchorARCore wrapper
                std::shared_ptr<arcore::Anchor> anchorShared(nativeAnchor);
                std::string key = VROStringUtil::toString64(anchorShared->getId());

                // Create VROGeospatialAnchor with the same ID as the native anchor
                std::shared_ptr<VROGeospatialAnchor> geoAnchor = std::make_shared<VROGeospatialAnchor>(
                    VROGeospatialAnchorType::Terrain, latitude, longitude, altitudeAboveTerrain, quaternion);
                geoAnchor->setId(key);
                geoAnchor->setResolveState(VROGeospatialAnchorResolveState::Success);

                // Create VROARAnchorARCore
                std::shared_ptr<VROARAnchorARCore> vAnchor = std::make_shared<VROARAnchorARCore>(
                    key, anchorShared, geoAnchor, session);

                // Add to maps
                session->addAnchor(vAnchor);

                if (onSuccess) onSuccess(geoAnchor);
            });
        },
        [onFailure](std::string error) {
            VROPlatformDispatchAsyncRenderer([onFailure, error] {
                if (onFailure) onFailure(error);
            });
        }
    );
}

void VROARSessionARCore::createRooftopAnchor(double latitude, double longitude, double altitudeAboveRooftop,
                                             VROQuaternion quaternion,
                                             std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                             std::function<void(std::string error)> onFailure) {
#if RVCCA_AVAILABLE
    if (getGeospatialAnchorProvider() == VROGeospatialAnchorProvider::ReactVision) {
        // Rooftop alt = device altitude + offset above rooftop (approximation)
        double absoluteAlt = _lastKnownGPSPose.altitude + altitudeAboveRooftop;
        std::string error;
        auto anchor = createLocalGPSAnchor(_session, _lastKnownGPSPose,
                                           latitude, longitude, absoluteAlt,
                                           VROGeospatialAnchorType::Rooftop, quaternion,
                                           shared_from_this(), _geospatialProviderRV.get(), error);
        if (anchor) { if (onSuccess) onSuccess(anchor); }
        else         { if (onFailure) onFailure(error);  }
        return;
    }
#endif
    if (_geospatialMode == arcore::GeospatialMode::Disabled) {
        if (onFailure) onFailure("Geospatial mode is disabled");
        return;
    }

    std::weak_ptr<VROARSessionARCore> weakSession = shared_from_this();

    _session->createRooftopAnchor(latitude, longitude, altitudeAboveRooftop, quaternion.X, quaternion.Y, quaternion.Z, quaternion.W,
        [weakSession, latitude, longitude, altitudeAboveRooftop, quaternion, onSuccess](arcore::Anchor *nativeAnchor) {
            VROPlatformDispatchAsyncRenderer([weakSession, latitude, longitude, altitudeAboveRooftop, quaternion, onSuccess, nativeAnchor] {
                std::shared_ptr<VROARSessionARCore> session = weakSession.lock();
                if (!session) {
                    delete nativeAnchor;
                    return;
                }

                // Create VROARAnchorARCore wrapper
                std::shared_ptr<arcore::Anchor> anchorShared(nativeAnchor);
                std::string key = VROStringUtil::toString64(anchorShared->getId());

                // Create VROGeospatialAnchor with the same ID as the native anchor
                std::shared_ptr<VROGeospatialAnchor> geoAnchor = std::make_shared<VROGeospatialAnchor>(
                    VROGeospatialAnchorType::Rooftop, latitude, longitude, altitudeAboveRooftop, quaternion);
                geoAnchor->setId(key);
                geoAnchor->setResolveState(VROGeospatialAnchorResolveState::Success);

                // Create VROARAnchorARCore
                std::shared_ptr<VROARAnchorARCore> vAnchor = std::make_shared<VROARAnchorARCore>(
                    key, anchorShared, geoAnchor, session);

                // Add to maps
                session->addAnchor(vAnchor);

                if (onSuccess) onSuccess(geoAnchor);
            });
        },
        [onFailure](std::string error) {
            VROPlatformDispatchAsyncRenderer([onFailure, error] {
                if (onFailure) onFailure(error);
            });
        }
    );
}

void VROARSessionARCore::removeGeospatialAnchor(std::shared_ptr<VROGeospatialAnchor> anchor) {
    if (!anchor) return;

    // Note: do NOT call _geospatialProviderRV->deleteAnchor() here.
    // removeGeospatialAnchor only removes the anchor from the local AR session.
    // Use rvDeleteGeospatialAnchor() to explicitly delete from the backend.

    // Search by ID because the caller may pass a dummy anchor (from nativeRemoveGeospatialAnchor)
    // that shares only the ID with the stored trackable, not the same pointer.
    std::shared_ptr<VROARAnchorARCore> foundAnchor = nullptr;
    const std::string &targetId = anchor->getId();
    for (std::shared_ptr<VROARAnchorARCore> vAnchor : _anchors) {
        auto trackable = vAnchor->getTrackable();
        if (trackable && trackable->getId() == targetId) {
            foundAnchor = vAnchor;
            break;
        }
    }

    if (foundAnchor) {
        // Detach the native anchor if one exists (ARCore path only)
        if (foundAnchor->getAnchorInternal()) {
            foundAnchor->getAnchorInternal()->detach();
        }
        removeAnchor(foundAnchor);
    }
}

#if RVCCA_AVAILABLE
static std::string rvEscJsonARC(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else out += c;
    }
    return out;
}

static std::string rvGeoAnchorToJsonARC(const ReactVisionCCA::GeospatialAnchorRecord &r) {
    char buf[128];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJsonARC(r.id) + "\",";
    snprintf(buf, sizeof(buf), "%.10f", r.lat); j += "\"lat\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.10f", r.lng); j += "\"lng\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.alt);  j += "\"alt\":"; j += buf; j += ",";
    j += "\"altitudeMode\":\"" + rvEscJsonARC(r.altitudeMode) + "\",";
    j += "\"name\":\"" + rvEscJsonARC(r.name) + "\",";
    j += "\"description\":\"" + rvEscJsonARC(r.description) + "\",";
    j += "\"createdAt\":\"" + rvEscJsonARC(r.createdAt) + "\",";
    j += "\"updatedAt\":\"" + rvEscJsonARC(r.updatedAt) + "\",";
    j += "\"sceneAssetId\":\"" + rvEscJsonARC(r.sceneAssetId) + "\",";
    j += "\"sceneId\":\"" + rvEscJsonARC(r.sceneId) + "\",";
    j += "\"userAssetId\":\"" + rvEscJsonARC(r.userAssetId) + "\",";
    snprintf(buf, sizeof(buf), "%.2f", r.distanceMeters); j += "\"distanceMeters\":"; j += buf;
    // creatorData
    j += ",\"creatorData\":{";
    j += "\"id\":\"" + rvEscJsonARC(r.creatorData.id) + "\",";
    j += "\"firstName\":\"" + rvEscJsonARC(r.creatorData.firstName) + "\",";
    j += "\"lastName\":\"" + rvEscJsonARC(r.creatorData.lastName) + "\"";
    j += "}";
    // sceneAssetData
    if (r.hasSceneAsset) {
        j += ",\"sceneAssetData\":{";
        j += "\"id\":\"" + rvEscJsonARC(r.sceneAssetData.id) + "\",";
        j += "\"name\":\"" + rvEscJsonARC(r.sceneAssetData.name) + "\",";
        j += "\"assetId\":\"" + rvEscJsonARC(r.sceneAssetData.assetId) + "\",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.scale); j += "\"scale\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.positionX); j += "\"positionX\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.positionY); j += "\"positionY\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.positionZ); j += "\"positionZ\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.rotationX); j += "\"rotationX\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.rotationY); j += "\"rotationY\":"; j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.4f", r.sceneAssetData.rotationZ); j += "\"rotationZ\":"; j += buf;
        j += ",\"teamAsset\":{";
        j += "\"id\":\"" + rvEscJsonARC(r.sceneAssetData.teamAsset.id) + "\",";
        j += "\"name\":\"" + rvEscJsonARC(r.sceneAssetData.teamAsset.name) + "\",";
        j += "\"fileUrl\":\"" + rvEscJsonARC(r.sceneAssetData.teamAsset.fileUrl) + "\",";
        snprintf(buf, sizeof(buf), "%lld", (long long)r.sceneAssetData.teamAsset.fileSize); j += "\"fileSize\":"; j += buf; j += ",";
        j += "\"assetType\":\"" + rvEscJsonARC(r.sceneAssetData.teamAsset.assetType) + "\"";
        j += "}";
        j += "}";
    }
    // sceneData
    if (r.hasScene) {
        j += ",\"sceneData\":{";
        j += "\"id\":\"" + rvEscJsonARC(r.sceneData.id) + "\",";
        j += "\"name\":\"" + rvEscJsonARC(r.sceneData.name) + "\",";
        snprintf(buf, sizeof(buf), "%.10f", r.sceneData.latitude);  j += "\"latitude\":";  j += buf; j += ",";
        snprintf(buf, sizeof(buf), "%.10f", r.sceneData.longitude); j += "\"longitude\":"; j += buf; j += ",";
        j += "\"planeDetection\":\"" + rvEscJsonARC(r.sceneData.planeDetection) + "\",";
        j += "\"planeDirection\":\"" + rvEscJsonARC(r.sceneData.planeDirection) + "\",";
        j += "\"createdAt\":\"" + rvEscJsonARC(r.sceneData.createdAt) + "\",";
        j += "\"sceneAssets\":[";
        for (size_t i = 0; i < r.sceneData.sceneAssets.size(); ++i) {
            const auto& sa = r.sceneData.sceneAssets[i];
            if (i > 0) j += ",";
            j += "{";
            j += "\"id\":\"" + rvEscJsonARC(sa.id) + "\",";
            j += "\"name\":\"" + rvEscJsonARC(sa.name) + "\",";
            j += "\"assetId\":\"" + rvEscJsonARC(sa.assetId) + "\",";
            snprintf(buf, sizeof(buf), "%.4f", sa.scale); j += "\"scale\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.positionX); j += "\"positionX\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.positionY); j += "\"positionY\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.positionZ); j += "\"positionZ\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.rotationX); j += "\"rotationX\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.rotationY); j += "\"rotationY\":"; j += buf; j += ",";
            snprintf(buf, sizeof(buf), "%.4f", sa.rotationZ); j += "\"rotationZ\":"; j += buf;
            j += ",\"teamAsset\":{";
            j += "\"id\":\"" + rvEscJsonARC(sa.teamAsset.id) + "\",";
            j += "\"name\":\"" + rvEscJsonARC(sa.teamAsset.name) + "\",";
            j += "\"fileUrl\":\"" + rvEscJsonARC(sa.teamAsset.fileUrl) + "\",";
            snprintf(buf, sizeof(buf), "%lld", (long long)sa.teamAsset.fileSize); j += "\"fileSize\":"; j += buf; j += ",";
            j += "\"assetType\":\"" + rvEscJsonARC(sa.teamAsset.assetType) + "\"";
            j += "}";
            j += "}";
        }
        j += "]";
        j += "}";
    }
    // userAssetData
    if (r.hasUserAsset) {
        j += ",\"userAssetData\":{";
        j += "\"id\":\"" + rvEscJsonARC(r.userAssetData.id) + "\",";
        j += "\"name\":\"" + rvEscJsonARC(r.userAssetData.name) + "\",";
        j += "\"description\":\"" + rvEscJsonARC(r.userAssetData.description) + "\",";
        j += "\"fileUrl\":\"" + rvEscJsonARC(r.userAssetData.fileUrl) + "\",";
        snprintf(buf, sizeof(buf), "%lld", (long long)r.userAssetData.fileSize); j += "\"fileSize\":"; j += buf; j += ",";
        j += "\"assetType\":\"" + rvEscJsonARC(r.userAssetData.assetType) + "\",";
        j += "\"externalUserId\":\"" + rvEscJsonARC(r.userAssetData.externalUserId) + "\",";
        j += "\"moderationStatus\":\"" + rvEscJsonARC(r.userAssetData.moderationStatus) + "\",";
        j += "\"createdAt\":\"" + rvEscJsonARC(r.userAssetData.createdAt) + "\"";
        j += "}";
    }
    j += "}";
    return j;
}
#endif // RVCCA_AVAILABLE

void VROARSessionARCore::rvGetGeospatialAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_geospatialProviderRV) {
        _geospatialProviderRV->getAnchor(anchorId,
            [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::GeospatialAnchorRecord> r) {
            if (callback) {
                if (r.success) callback(true, rvGeoAnchorToJsonARC(r.data), "");
                else            callback(false, "", r.error.message);
            }
        });
        return;
    }
#endif
    if (callback) callback(false, "", "ReactVision geospatial provider not available");
}

void VROARSessionARCore::rvFindNearbyGeospatialAnchors(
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
                        json += rvGeoAnchorToJsonARC(r.data[i]);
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

void VROARSessionARCore::rvUpdateGeospatialAnchor(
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
                if (r.success) callback(true, rvGeoAnchorToJsonARC(r.data), "");
                else            callback(false, "", r.error.message);
            }
        });
        return;
    }
#endif
    if (callback) callback(false, "", "ReactVision geospatial provider not available");
}

void VROARSessionARCore::rvUploadAsset(
    const std::string& filePath,
    const std::string& assetType,
    const std::string& fileName,
    const std::string& appUserId,
    std::function<void(bool, std::string, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_geospatialProviderRV) {
        // Strip "file://" prefix — std::ifstream needs a plain filesystem path
        std::string path = filePath;
        if (path.rfind("file://", 0) == 0) path = path.substr(7);
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) {
            if (callback) callback(false, "", "", "Failed to open file: " + path);
            return;
        }
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        file.close();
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

void VROARSessionARCore::rvDeleteGeospatialAnchor(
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

void VROARSessionARCore::rvListGeospatialAnchors(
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
                        json += rvGeoAnchorToJsonARC(anchors[i]);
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
static std::string rvSceneAssetToJsonARC(const ReactVisionCCA::SceneAPIAsset& a) {
    char buf[256];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJsonARC(a.id) + "\",";
    j += "\"name\":\"" + rvEscJsonARC(a.name) + "\",";
    j += "\"description\":\"" + rvEscJsonARC(a.description) + "\",";
    j += "\"fileUrl\":\"" + rvEscJsonARC(a.fileUrl) + "\",";
    j += "\"fileSize\":" + std::to_string(a.fileSize) + ",";
    j += "\"assetTypeName\":\"" + rvEscJsonARC(a.assetTypeName) + "\",";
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
    j += "\"triggerImageUrl\":\"" + rvEscJsonARC(a.triggerImageUrl) + "\",";
    j += "\"triggerImageOrientation\":\"" + rvEscJsonARC(a.triggerImageOrientation) + "\",";
    snprintf(buf, sizeof(buf), "%.6f", a.triggerImagePhysicalWidthM);
    j += "\"triggerImagePhysicalWidthM\":"; j += buf; j += ",";
    j += "\"createdAt\":\"" + rvEscJsonARC(a.createdAt) + "\",";
    j += "\"updatedAt\":\"" + rvEscJsonARC(a.updatedAt) + "\"";
    j += "}";
    return j;
}

static std::string rvCloudAssetToJsonARC(const ReactVisionCCA::CloudAnchorAsset& a) {
    char buf[256];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJsonARC(a.id) + "\",";
    j += "\"name\":\"" + rvEscJsonARC(a.name) + "\",";
    j += "\"fileUrl\":\"" + rvEscJsonARC(a.fileUrl) + "\",";
    j += "\"assetType\":\"" + rvEscJsonARC(a.assetType) + "\",";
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

// WS-C: mirrors rvMatrixToCsv() in VROARSessioniOS.cpp — 16 comma-separated
// floats (column-major, matching getArray()) so the transform can cross the
// RN bridge as an opaque string. See VROARSession::rvFinishScan().
static std::string rvMatrixToCsvARC(const VROMatrix4f& m) {
    const float* a = m.getArray();
    std::string csv;
    char buf[32];
    for (int i = 0; i < 16; ++i) {
        snprintf(buf, sizeof(buf), i == 0 ? "%g" : ",%g", a[i]);
        csv += buf;
    }
    return csv;
}

static std::string rvCloudAnchorToJsonARC(const ReactVisionCCA::CloudAnchorRecord& r) {
    char buf[128];
    std::string j = "{";
    j += "\"id\":\"" + rvEscJsonARC(r.id) + "\",";
    j += "\"projectId\":\"" + rvEscJsonARC(r.projectId) + "\",";
    j += "\"name\":\"" + rvEscJsonARC(r.name) + "\",";
    j += "\"description\":\"" + rvEscJsonARC(r.description) + "\",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraFx); j += "\"cameraFx\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraFy); j += "\"cameraFy\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraCx); j += "\"cameraCx\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f", r.cameraCy); j += "\"cameraCy\":"; j += buf; j += ",";
    j += "\"imageWidth\":" + std::to_string(r.imageWidth) + ",";
    j += "\"imageHeight\":" + std::to_string(r.imageHeight) + ",";
    j += "\"descriptorsUrl\":\"" + rvEscJsonARC(r.descriptorsUrl) + "\",";
    j += "\"descriptorCount\":" + std::to_string(r.descriptorCount) + ",";
    j += "\"keypointCount\":" + std::to_string(r.keypointCount) + ",";
    snprintf(buf, sizeof(buf), "%.10f", r.latitude);  j += "\"latitude\":";  j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.10f", r.longitude); j += "\"longitude\":"; j += buf; j += ",";
    snprintf(buf, sizeof(buf), "%.4f",  r.altitude);  j += "\"altitude\":";  j += buf; j += ",";
    j += "\"platform\":\"" + rvEscJsonARC(r.platform) + "\",";
    j += "\"deviceModel\":\"" + rvEscJsonARC(r.deviceModel) + "\",";
    j += "\"externalUserId\":\"" + rvEscJsonARC(r.externalUserId) + "\",";
    j += std::string("\"isPublic\":") + (r.isPublic ? "true" : "false") + ",";
    j += "\"resolveCount\":" + std::to_string(r.resolveCount) + ",";
    j += "\"successfulResolveCount\":" + std::to_string(r.successfulResolveCount) + ",";
    snprintf(buf, sizeof(buf), "%.4f", r.averageConfidence); j += "\"averageConfidence\":"; j += buf; j += ",";
    j += "\"lastResolvedAt\":\"" + rvEscJsonARC(r.lastResolvedAt) + "\",";
    j += "\"createdAt\":\"" + rvEscJsonARC(r.createdAt) + "\",";
    j += "\"tags\":[";
    for (size_t i = 0; i < r.tags.size(); ++i) {
        if (i > 0) j += ",";
        j += "\"" + rvEscJsonARC(r.tags[i]) + "\"";
    }
    j += "],\"assets\":[";
    for (size_t i = 0; i < r.assets.size(); ++i) {
        if (i > 0) j += ",";
        j += rvCloudAssetToJsonARC(r.assets[i]);
    }
    j += "]}";
    return j;
}
#endif // RVCCA_AVAILABLE

void VROARSessionARCore::rvCancelOperations() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            p->cancelAllOperations();
            p->cancelScan();
        }
    }
#endif
}

void VROARSessionARCore::rvStartScan() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                pwarn("rvStartScan: %s. Nothing was scanned.", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->startScan();
            return;
        }
    }
#endif
    // Said out loud rather than returned silently. startScan() has no callback, so a missing
    // provider used to be indistinguishable from a scan that started — the app would only find
    // out at finishScan(), a walk around the room later.
    pwarn("rvStartScan: no ReactVision cloud anchor provider. Set com.reactvision.RVApiKey and "
          "com.reactvision.RVProjectId in AndroidManifest or a session, and "
          "provider=\"reactvision\" on the navigator. Nothing was scanned.");
}

std::string VROARSessionARCore::rvGetScanStatusJson() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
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
    }
#endif
    return "{\"available\":false}";
}

std::string VROARSessionARCore::rvGetScanDiagnosticsJson() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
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
    }
#endif
    return "{\"valid\":false}";
}

void VROARSessionARCore::rvFinishScan(
    int ttlDays,
    std::function<void(bool, std::string, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->finishScan(ttlDays,
                [callback](const std::string& cloudAnchorId, const VROMatrix4f& locationTransform) {
                    if (callback) callback(true, cloudAnchorId, rvMatrixToCsvARC(locationTransform), "");
                },
                [callback](const std::string& error, ReactVisionCCA::RVCCACloudAnchorProvider::ErrorCode) {
                    if (callback) callback(false, "", "", error);
                });
            return;
        }
    }
#endif
    if (callback) callback(false, "", "", "ReactVision cloud anchor provider not available");
}

// ── Continuous VPS map localisation ─────────────────────────────────────────

bool VROARSessionARCore::rvLoadVPSMap(const std::string& rvmapBytes) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        return _cloudAnchorProviderRV->loadVPSMap(rvmapBytes);
    }
#endif
    return false;
}

void VROARSessionARCore::rvUnloadVPSMap() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        _cloudAnchorProviderRV->unloadVPSMap();
    }
#endif
}

bool VROARSessionARCore::rvIsVPSMapLoaded() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        return _cloudAnchorProviderRV->isVPSMapLoaded();
    }
#endif
    return false;
}

bool VROARSessionARCore::rvStartVPSServerSession() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        return _cloudAnchorProviderRV->startVPSServerSession();
    }
#endif
    return false;
}

void VROARSessionARCore::rvStopVPSServerSession() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        _cloudAnchorProviderRV->stopVPSServerSession();
    }
#endif
}

bool VROARSessionARCore::rvReportVPSServerFix(const VROMatrix4f &T_world_cam, const VROMatrix4f &T_map_cam,
                                              int inliers) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        return _cloudAnchorProviderRV->reportVPSServerFix(T_world_cam, T_map_cam, inliers);
    }
#endif
    return false;
}

bool VROARSessionARCore::rvGetVPSWorldFromMap(VROMatrix4f &T_world_map) const {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        return _cloudAnchorProviderRV->vpsGetWorldFromMap(T_world_map);
    }
#endif
    return false;
}

std::string VROARSessionARCore::rvGetVPSLocalizationJson() {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        bool serverMode = _cloudAnchorProviderRV->isVPSServerSession();
        bool loaded = serverMode || _cloudAnchorProviderRV->isVPSMapLoaded();
        bool converged = _cloudAnchorProviderRV->vpsIsConverged();
        std::ostringstream os;
        os << "{\"available\":true"
           << ",\"loaded\":" << (loaded ? "true" : "false")
           << ",\"mode\":\"" << (serverMode ? "server" : "device") << "\""
           << ",\"converged\":" << (converged ? "true" : "false");
        int inliers = 0; float reprojRms = 0.f;
        if (_cloudAnchorProviderRV->vpsGetLastHit(inliers, reprojRms)) {
            os << ",\"lastHitInliers\":" << inliers
               << ",\"lastHitReprojRms\":" << reprojRms;
        }
        VROMatrix4f renderPose;
        if (converged && _cloudAnchorProviderRV->vpsGetRenderPose(renderPose)) {
            os << ",\"renderPose\":\"" << rvMatrixToCsvARC(renderPose) << "\"";
        }
        VROMatrix4f worldFromMap;
        if (converged && _cloudAnchorProviderRV->vpsGetWorldFromMap(worldFromMap)) {
            os << ",\"worldFromMap\":\"" << rvMatrixToCsvARC(worldFromMap) << "\"";
        }
        os << "}";
        return os.str();
    }
#endif
    return "{\"available\":false}";
}

void VROARSessionARCore::rvGetCloudAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->getCloudAnchor(anchorId,
                [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::CloudAnchorRecord> r) {
                if (callback) {
                    if (r.success) callback(true, rvCloudAnchorToJsonARC(r.data), "");
                    else            callback(false, "", r.error.message);
                }
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvListCloudAnchors(
    int limit, int offset,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->listCloudAnchors(limit, offset,
                [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::CloudAnchorRecord>> r) {
                if (callback) {
                    if (r.success) {
                        std::string json = "[";
                        for (size_t i = 0; i < r.data.size(); ++i) {
                            if (i > 0) json += ",";
                            json += rvCloudAnchorToJsonARC(r.data[i]);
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
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvUpdateCloudAnchor(
    const std::string& anchorId,
    const std::string& name,
    const std::string& description,
    bool isPublic,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->updateCloudAnchor(anchorId, name, description, isPublic,
                [callback](ReactVisionCCA::ApiResult<ReactVisionCCA::CloudAnchorRecord> r) {
                if (callback) {
                    if (r.success) callback(true, rvCloudAnchorToJsonARC(r.data), "");
                    else            callback(false, "", r.error.message);
                }
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvDeleteCloudAnchor(
    const std::string& anchorId,
    std::function<void(bool, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->deleteCloudAnchor(anchorId,
                [callback](bool success, ReactVisionCCA::ApiError err) {
                if (callback) callback(success, success ? "" : err.message);
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvFindNearbyCloudAnchors(
    double lat, double lng, double radius, int limit,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->findNearbyCloudAnchors(lat, lng, radius, limit,
                [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::CloudAnchorRecord>> r) {
                if (callback) {
                    if (r.success) {
                        std::string json = "[";
                        for (size_t i = 0; i < r.data.size(); ++i) {
                            if (i > 0) json += ",";
                            json += rvCloudAnchorToJsonARC(r.data[i]);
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
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvAttachAssetToCloudAnchor(
    const std::string& anchorId,
    const std::string& fileUrl,
    int64_t fileSize,
    const std::string& name,
    const std::string& assetType,
    const std::string& externalUserId,
    std::function<void(bool, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->attachAssetToCloudAnchor(anchorId, fileUrl, fileSize, name, assetType, externalUserId,
                [callback](bool success, ReactVisionCCA::ApiError err) {
                if (callback) callback(success, success ? "" : err.message);
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvRemoveAssetFromCloudAnchor(
    const std::string& anchorId,
    const std::string& assetId,
    std::function<void(bool, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->removeAssetFromCloudAnchor(anchorId, assetId,
                [callback](bool success, ReactVisionCCA::ApiError err) {
                if (callback) callback(success, success ? "" : err.message);
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvTrackCloudAnchorResolution(
    const std::string& anchorId,
    bool success,
    double confidence,
    int matchCount,
    int inlierCount,
    int processingTimeMs,
    const std::string& platform,
    const std::string& externalUserId,
    std::function<void(bool, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->trackResolution(anchorId, success, confidence, matchCount, inlierCount,
                processingTimeMs, platform, externalUserId,
                [callback](bool ok, ReactVisionCCA::ApiError err) {
                if (callback) callback(ok, ok ? "" : err.message);
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvGetProject(
    const std::string& projectId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->getProject(projectId,
                [callback](ReactVisionCCA::ApiResult<std::string> r) {
                if (callback) {
                    callback(r.success, r.data, r.success ? "" : r.error.message);
                }
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvGetScene(
    const std::string& sceneId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->getScene(sceneId,
                [callback](ReactVisionCCA::ApiResult<std::string> r) {
                if (callback) {
                    callback(r.success, r.data, r.success ? "" : r.error.message);
                }
            });
            return;
        }
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

void VROARSessionARCore::rvGetSceneAssets(
    const std::string& sceneId,
    std::function<void(bool, std::string, std::string)> callback) {
#if RVCCA_AVAILABLE
    if (_cloudAnchorProviderRV) {
        auto p = _cloudAnchorProviderRV->getProvider();
        if (p) {
            if (!rvHasCredentials()) {
                if (callback) callback(false, "", VROReactVisionAuth::kNoCredentialsError);
                return;
            }
            p->getSceneAssets(sceneId,
                [callback](ReactVisionCCA::ApiResult<std::vector<ReactVisionCCA::SceneAPIAsset>> r) {
                if (callback) {
                    if (r.success) {
                        std::string json = "[";
                        for (size_t i = 0; i < r.data.size(); ++i) {
                            if (i > 0) json += ",";
                            json += rvSceneAssetToJsonARC(r.data[i]);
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
    }
#endif
    if (callback) callback(false, "", "ReactVision cloud anchor provider not available");
}

#pragma mark - Scene Semantics API

bool VROARSessionARCore::isSemanticModeSupported() const {
    if (!_session) return false;

    // Check if ARCore supports semantic mode on this device
    // This also validates that the ARCore version is 1.40+
    return _session->isSemanticModeSupported(arcore::SemanticMode::Enabled);
}

void VROARSessionARCore::setSemanticModeEnabled(bool enabled) {
    pinfo("setSemanticModeEnabled called with enabled=%s (current: _semanticMode=%d, _semanticModeEnabled=%s)",
          enabled ? "true" : "false", (int)_semanticMode, _semanticModeEnabled ? "true" : "false");

    if (!_session) {
        pwarn("setSemanticModeEnabled: No session, returning early");
        return;
    }

    arcore::SemanticMode newMode = enabled ? arcore::SemanticMode::Enabled : arcore::SemanticMode::Disabled;

    // Avoid unnecessary reconfiguration if mode hasn't changed
    // Check both the ARCore mode AND the enabled flag to handle initialization properly
    if (_semanticMode == newMode && _semanticModeEnabled == enabled) {
        pinfo("setSemanticModeEnabled: Mode unchanged, returning early");
        return;
    }

    // Check if semantic mode is supported before enabling
    if (enabled && !isSemanticModeSupported()) {
        pwarn("⚠️ Scene Semantics is not supported on this device, ignoring setSemanticModeEnabled(true)");
        return;
    }

    _semanticMode = newMode;
    _semanticModeEnabled = enabled;
    pinfo("setSemanticModeEnabled: About to call updateARCoreConfig with _semanticMode=%d", (int)_semanticMode);

    if (updateARCoreConfig()) {
        pinfo("Scene Semantics mode set to %s", enabled ? "ENABLED" : "DISABLED");
    } else {
        pwarn("⚠️ Failed to update ARCore config for Scene Semantics");
        // Revert the state
        _semanticMode = arcore::SemanticMode::Disabled;
        _semanticModeEnabled = false;
    }
}

void VROARSessionARCore::startRecording(const VROARRecordingConfig &config,
                                        std::function<void()> onSuccess,
                                        std::function<void(std::string error)> onFailure) {
    if (!_recordingJavaCallback) {
        if (onFailure) {
            onFailure("No recording callback registered (setRecordingJavaCallback was not called)");
        }
        return;
    }
    // The actual video/IMU/sidecar setup already happened in Java before this
    // was called (see ARScene.startRecording()) — this just tells updateFrame()
    // to start calling recordFrameForRecording() each frame.
    // Depth only flows if the session was already measuring it: enabling it here
    // would reconfigure ARCore mid-recording.
    _recordingDepth = config.depth && _session != nullptr && isDepthCaptureEnabled() &&
                      isDepthModeEnabled() &&
                      _session->isDepthModeSupported(arcore::DepthMode::Automatic);
    _lastRecordedDepthTimestampNs = -1;
    _lastRecordedFrameTimestampNs = -1;
    _recordingRepeatedFrames = 0;
    // The torch needs a reconfigure (a pause and resume of ARCore), so it is set once,
    // here, before the first recorded frame. ARCore has no exposure control, so
    // config.maxExposureSeconds is not honoured on Android.
    _recordingTorch = config.torch && !_frontCameraEnabled && _session != nullptr;
    if (_recordingTorch && !_torchRequested) {
        updateARCoreConfig();
    }
    if (config.maxExposureSeconds > 0) {
        pinfo("VROARSessionARCore: ARCore cannot cap the exposure, recording with the camera's own");
    }
    _recordingStatus = VROARRecordingStatus::Recording;
    if (onSuccess) {
        onSuccess();
    }
}

bool VROARSessionARCore::setTorchEnabled(bool enabled, std::string *outError) {
    std::string error;
    if (!_session) {
        error = "The AR session is not ready";
    } else if (enabled && _frontCameraEnabled) {
        error = "The front camera has no torch";
    } else if (_torchRequested == enabled) {
        return true;
    } else {
        _torchRequested = enabled;
        // The recording already has it on, and keeps it.
        if (_recordingTorch || updateARCoreConfig()) {
            return true;
        }
        _torchRequested = !enabled;
        updateARCoreConfig();
        error = "ARCore could not change the torch";
    }
    if (outError) {
        *outError = error;
    }
    return false;
}

void VROARSessionARCore::getRecordingImageSize(int *outWidth, int *outHeight) const {
    *outWidth = 0;
    *outHeight = 0;
    if (_frame && _frame->getTimestampNs() > 0) {
        _frame->getImageDimensions(outWidth, outHeight);
    }
}

bool VROARSessionARCore::isRecordingDepthSupported() const {
    return _session != nullptr && _session->isDepthModeSupported(arcore::DepthMode::Automatic);
}

void VROARSessionARCore::stopRecording(std::function<void(const VROARRecordingResult &result)> onStopped) {
    VROARRecordingStatus status = _recordingStatus;
    _recordingStatus = VROARRecordingStatus::None;
    _recordingDepth = false;
    if (status != VROARRecordingStatus::None) {
        pinfo("VROARSessionARCore: recording stopped, %d repeated ARCore frames not recorded",
              _recordingRepeatedFrames);
    }
    setRecordingJavaCallback(nullptr);
    if (_recordingTorch) {
        _recordingTorch = false;
        if (!_torchRequested) {
            updateARCoreConfig();
        }
    }
    if (onStopped) {
        VROARRecordingResult result;
        if (status == VROARRecordingStatus::Recording) {
            result.success = true;
        } else {
            result.error = status == VROARRecordingStatus::IOError ? "Recording stopped after a write error"
                                                                    : "Not recording";
        }
        onStopped(result);
    }
}

VROARRecordingStatus VROARSessionARCore::getRecordingStatus() const {
    return _recordingStatus;
}

VROARCaptureConditions VROARSessionARCore::getCaptureConditions() const {
    std::lock_guard<std::mutex> lock(_captureMutex);
    return _captureMonitor.getConditions();
}

void VROARSessionARCore::updateCaptureConditions(VROARFrameARCore *arFrame) {
    int64_t exposureNs = -1;
    int32_t iso = -1;
    _frame->getExposure(&exposureNs, &iso);
    _frameExposureSeconds = exposureNs > 0 ? exposureNs / 1e9 : -1;
    _frameIso = iso > 0 ? iso : -1;
    // Pixel intensity is only defined in ambient-intensity mode; HDR leaves it at 0
    float light = _lightingMode == arcore::LightingMode::AmbientIntensity ? arFrame->getAmbientLightIntensity() : -1;
    _frameLight = light > 0 ? light : -1;

    std::shared_ptr<VROARCamera> camera = arFrame->getCamera();
    VROARTrackingState state = camera->getTrackingState();
    _frameTrackingState = state == VROARTrackingState::Normal ? 0 :
                          state == VROARTrackingState::Limited ? 1 : 2;
    _frameTrackingReason = _frameTrackingState == 0 ? 0 : (int) _frame->getTrackingFailureReason();

    float fx = 0, fy = 0, cx = 0, cy = 0;
    std::shared_ptr<VROARCameraARCore> cameraARCore = std::dynamic_pointer_cast<VROARCameraARCore>(camera);
    if (cameraARCore) {
        cameraARCore->getImageIntrinsics(&fx, &fy, &cx, &cy);
    }
    int width = 0, height = 0;
    _frame->getImageDimensions(&width, &height);

    std::lock_guard<std::mutex> lock(_captureMutex);
    _captureMonitor.update(_frame->getTimestampNs() / 1e9, camera->getRotation(), fx, width,
                           _frameExposureSeconds, _frameIso, _frameLight, false,
                           _frameTrackingState == 0);
}

void VROARSessionARCore::setRecordingJavaCallback(jobject javaARScene) {
    JNIEnv *env = VROPlatformGetJNIEnv();
    if (_recordingJavaCallback) {
        env->DeleteGlobalRef(_recordingJavaCallback);
        _recordingJavaCallback = nullptr;
    }
    _recordingObtainBufferMethod = nullptr;
    _recordingFrameMethod = nullptr;
    if (javaARScene) {
        jclass cls = env->GetObjectClass(javaARScene);
        // Checked one at a time: GetMethodID must not run with the first one's exception pending.
        _recordingObtainBufferMethod = env->GetMethodID(cls, "obtainRecordingFrameBuffer", "(I)Ljava/nio/ByteBuffer;");
        if (_recordingObtainBufferMethod) {
            _recordingFrameMethod = env->GetMethodID(cls, "onRecordingFrame", "(Ljava/nio/ByteBuffer;[B[B)V");
        }
        env->DeleteLocalRef(cls);
        if (!_recordingObtainBufferMethod || !_recordingFrameMethod) {
            env->ExceptionClear();
            perr("VROARSessionARCore: ARScene has no recording frame methods; not recording frames");
            _recordingObtainBufferMethod = nullptr;
            _recordingFrameMethod = nullptr;
            return;
        }
        _recordingJavaCallback = env->NewGlobalRef(javaARScene);
    }
}

bool VROARSessionARCore::isRecordingFor(jobject javaARScene) const {
    if (!_recordingJavaCallback || !javaARScene) {
        return false;
    }
    JNIEnv *env = VROPlatformGetJNIEnv();
    return env->IsSameObject(_recordingJavaCallback, javaARScene);
}

void VROARSessionARCore::reportRecordingError(std::string error) {
    _recordingStatus = VROARRecordingStatus::IOError;
    pwarn("VROARSessionARCore recording error: %s", error.c_str());
}

// The frame's camera image goes into a buffer Java pools for its recorder thread,
// which repacks and encodes it there (com.viro.core.internal.ARSessionRecorder).
// This thread only copies the planes, so the camera never waits on the encoder.
// Layout of that buffer: a metadata block, then the Y plane, then the chroma
// planes, each copied with its own strides. The metadata offsets are mirrored in
// ARSessionRecorder (META_*); keep the two in step.
static const int kRecordingMetaBytes = 256;
static const int kRecordingMetaInts = 0;          // int32[16], see below
static const int kRecordingMetaTimestamp = 64;    // int64 frame timestamp, ns
static const int kRecordingMetaDepthTimestamp = 72; // int64 depth timestamp, ns
static const int kRecordingMetaPose = 80;         // float[11]: qx,qy,qz,qw, px,py,pz, fx,fy,cx,cy
static const int kRecordingMetaGeo = 128;         // double[7]: hasGps, lat, lon, alt, hAccuracy, heading, headingAccuracy
static const int kRecordingMetaConditions = 184;  // double[5]: exposure s, ISO, pixel intensity, tracking state, reason

void VROARSessionARCore::recordFrameForRecording(VROARFrameARCore *arFrame) {
    if (!_recordingJavaCallback || !_recordingObtainBufferMethod || !_recordingFrameMethod) {
        return;
    }
    int64_t frameTimestampNs = _frame->getTimestampNs();
    if (frameTimestampNs <= _lastRecordedFrameTimestampNs) {
        _recordingRepeatedFrames++;
        return;
    }
    arcore::Image *img = nullptr;
    arcore::ImageRetrievalStatus status = _frame->acquireCameraImage(&img);
    if (status != arcore::ImageRetrievalStatus::Success || !img) {
        return; // no image this frame; skip rather than write a video-less line
    }
    std::unique_ptr<arcore::Image> image(img);

    int width = image->getWidth();
    int height = image->getHeight();
    int yStride = image->getPlaneRowStride(0);
    int uStride = image->getPlaneRowStride(1);
    int uPixelStride = image->getPlanePixelStride(1);
    int vStride = image->getPlaneRowStride(2);
    int vPixelStride = image->getPlanePixelStride(2);

    const uint8_t *yData = nullptr; int yLen = 0;
    const uint8_t *uData = nullptr; int uLen = 0;
    const uint8_t *vData = nullptr; int vLen = 0;
    image->getPlaneData(0, &yData, &yLen);
    image->getPlaneData(1, &uData, &uLen);
    image->getPlaneData(2, &vData, &vLen);
    if (!yData || !uData || !vData || yLen <= 0 || uLen <= 0 || vLen <= 0) {
        return;
    }

    // Interleaved chroma (NV12 or NV21) is one block of memory that both planes
    // point into, one byte apart: copy it once.
    const uint8_t *chroma = nullptr;
    int chromaLen = 0, uOffset = 0, vOffset = 0;
    int yOffset = kRecordingMetaBytes;
    if (uPixelStride == 2 && vPixelStride == 2 && (vData == uData + 1 || uData == vData + 1)) {
        chroma = std::min(uData, vData);
        chromaLen = (int) (std::max(uData + uLen, vData + vLen) - chroma);
        uOffset = yOffset + yLen + (int) (uData - chroma);
        vOffset = yOffset + yLen + (int) (vData - chroma);
    } else {
        uOffset = yOffset + yLen;
        vOffset = uOffset + uLen;
    }
    int imageBytes = yLen + (chroma ? chromaLen : uLen + vLen);

    // A null buffer means the recorder thread is still busy with earlier frames:
    // this frame is dropped whole, before the GPS fix or depth below are taken, so
    // the next recorded frame still carries them.
    JNIEnv *env = VROPlatformGetJNIEnv();
    jobject buffer = env->CallObjectMethod(_recordingJavaCallback, _recordingObtainBufferMethod, (jint) imageBytes);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        return;
    }
    if (!buffer) {
        return;
    }
    uint8_t *dst = (uint8_t *) env->GetDirectBufferAddress(buffer);
    if (!dst || env->GetDirectBufferCapacity(buffer) < (jlong) kRecordingMetaBytes + imageBytes) {
        env->DeleteLocalRef(buffer);
        return;
    }
    memcpy(dst + yOffset, yData, (size_t) yLen);
    if (chroma) {
        memcpy(dst + yOffset + yLen, chroma, (size_t) chromaLen);
    } else {
        memcpy(dst + uOffset, uData, (size_t) uLen);
        memcpy(dst + vOffset, vData, (size_t) vLen);
    }
    image.reset();

    std::shared_ptr<VROARCamera> camera = arFrame->getCamera();
    VROMatrix4f rotation = camera->getRotation();
    VROVector3f position = camera->getPosition();
    VROQuaternion q(rotation);

    float fx = 0, fy = 0, cx = 0, cy = 0;
    std::shared_ptr<VROARCameraARCore> cameraARCore = std::dynamic_pointer_cast<VROARCameraARCore>(camera);
    if (cameraARCore) {
        cameraARCore->getImageIntrinsics(&fx, &fy, &cx, &cy);
    }

    int64_t timestampNs = frameTimestampNs;
    _lastRecordedFrameTimestampNs = frameTimestampNs;

    std::vector<uint8_t> depthData, confidenceData;
    int depthWidth = 0, depthHeight = 0;
    int64_t depthTimestampNs = 0;
    bool hasDepth = _recordingDepth &&
        copyDepthForRecording(depthData, confidenceData, &depthWidth, &depthHeight, &depthTimestampNs);

    // geo = [hasGps(0/1), lat, lon, alt, hAccuracy, heading,
    // headingAccuracy], as doubles: float32 would quantise lat/lon to about
    // half a metre. The heading is the camera's forward bearing (see
    // setCameraHeading()), which is what the recording format specifies. Only attached when a new position has arrived since the
    // last recorded pose (see setLastKnownLocation()), so a fix is tagged
    // once, near the instant it arrived. The Java side writes the heading as
    // null when its accuracy is negative (no valid heading yet).
    VROGeospatialPose gps;
    bool hasFreshGps;
    double cameraHeading, cameraHeadingAccuracy;
    {
        std::lock_guard<std::mutex> lk(_gpsPoseMutex);
        gps = _lastKnownGPSPose;
        cameraHeading = _cameraHeading;
        cameraHeadingAccuracy = _cameraHeadingAccuracy;
        hasFreshGps = gps.isValid() && _gpsFixSeq != _lastRecordingGpsFixSeq;
        if (hasFreshGps) {
            _lastRecordingGpsFixSeq = _gpsFixSeq;
        }
    }

    // ints = [width, height, yOffset, yRowStride, uOffset, uRowStride, uPixelStride,
    // vOffset, vRowStride, vPixelStride, depthWidth, depthHeight, hasConditions].
    int32_t ints[16] = { width, height, yOffset, yStride, uOffset, uStride, uPixelStride,
                         vOffset, vStride, vPixelStride, depthWidth, depthHeight, 1 };
    float pose[11] = { q.X, q.Y, q.Z, q.W, position.x, position.y, position.z, fx, fy, cx, cy };
    double geo[7] = {
        hasFreshGps ? 1.0 : 0.0,
        gps.latitude,
        gps.longitude,
        gps.altitude,
        gps.horizontalAccuracy,
        cameraHeading,
        cameraHeadingAccuracy
    };
    // conditions = [exposure seconds, ISO, pixel intensity, tracking state (0 normal,
    // 1 limited, 2 not available), arcore::TrackingFailureReason]; -1 where unknown.
    // Set by updateCaptureConditions() for this same frame.
    double conditions[5] = { _frameExposureSeconds, _frameIso, _frameLight,
                             (double) _frameTrackingState, (double) _frameTrackingReason };
    int64_t depthTimestamp = hasDepth ? depthTimestampNs : 0;
    memcpy(dst + kRecordingMetaInts, ints, sizeof(ints));
    memcpy(dst + kRecordingMetaTimestamp, &timestampNs, sizeof(timestampNs));
    memcpy(dst + kRecordingMetaDepthTimestamp, &depthTimestamp, sizeof(depthTimestamp));
    memcpy(dst + kRecordingMetaPose, pose, sizeof(pose));
    memcpy(dst + kRecordingMetaGeo, geo, sizeof(geo));
    memcpy(dst + kRecordingMetaConditions, conditions, sizeof(conditions));

    // Depth is tightly packed: 16-bit millimetres, and 8-bit confidence, both of
    // the depth map's size. Null when this frame carries no new depth.
    jbyteArray depthArr = nullptr, confidenceArr = nullptr;
    if (hasDepth) {
        depthArr = env->NewByteArray((jsize) depthData.size());
        env->SetByteArrayRegion(depthArr, 0, (jsize) depthData.size(), (const jbyte *) depthData.data());
        confidenceArr = env->NewByteArray((jsize) confidenceData.size());
        env->SetByteArrayRegion(confidenceArr, 0, (jsize) confidenceData.size(), (const jbyte *) confidenceData.data());
    }

    env->CallVoidMethod(_recordingJavaCallback, _recordingFrameMethod, buffer, depthArr, confidenceArr);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (depthArr) {
        env->DeleteLocalRef(depthArr);
        env->DeleteLocalRef(confidenceArr);
    }
    env->DeleteLocalRef(buffer);
}

// Depth frames go out at most every 100 ms by their own timestamp; a depth image
// ARCore has not refreshed since the last one carries the same timestamp.
static const int64_t kRecordingMinDepthIntervalNs = 100000000;

bool VROARSessionARCore::copyDepthForRecording(std::vector<uint8_t> &depth,
                                               std::vector<uint8_t> &confidence,
                                               int *width, int *height, int64_t *timestampNs) {
    arcore::Image *depthRaw = nullptr;
    if (_frame->acquireDepthImage(&depthRaw) != arcore::ImageRetrievalStatus::Success || !depthRaw) {
        return false;
    }
    std::unique_ptr<arcore::Image> depthImage(depthRaw);

    int64_t depthTimestamp = depthImage->getTimestampNs();
    if (_lastRecordedDepthTimestampNs >= 0 &&
        depthTimestamp - _lastRecordedDepthTimestampNs < kRecordingMinDepthIntervalNs) {
        return false;
    }

    arcore::Image *confidenceRaw = nullptr;
    if (_frame->acquireDepthConfidenceImage(&confidenceRaw) != arcore::ImageRetrievalStatus::Success ||
        !confidenceRaw) {
        return false;
    }
    std::unique_ptr<arcore::Image> confidenceImage(confidenceRaw);

    int w = depthImage->getWidth();
    int h = depthImage->getHeight();
    if (w <= 0 || h <= 0 || confidenceImage->getWidth() != w || confidenceImage->getHeight() != h) {
        return false;
    }

    const uint8_t *depthPlane = nullptr; int depthLen = 0;
    const uint8_t *confidencePlane = nullptr; int confidenceLen = 0;
    depthImage->getPlaneData(0, &depthPlane, &depthLen);
    confidenceImage->getPlaneData(0, &confidencePlane, &confidenceLen);
    int depthRowStride = depthImage->getPlaneRowStride(0);
    int confidenceRowStride = confidenceImage->getPlaneRowStride(0);
    if (!depthPlane || !confidencePlane ||
        depthImage->getPlanePixelStride(0) != 2 || confidenceImage->getPlanePixelStride(0) != 1 ||
        depthRowStride < w * 2 || confidenceRowStride < w ||
        depthLen < (h - 1) * depthRowStride + w * 2 ||
        confidenceLen < (h - 1) * confidenceRowStride + w) {
        return false;
    }

    depth.resize((size_t) w * h * 2);
    confidence.resize((size_t) w * h);
    for (int row = 0; row < h; row++) {
        memcpy(depth.data() + (size_t) row * w * 2, depthPlane + (size_t) row * depthRowStride, (size_t) w * 2);
        memcpy(confidence.data() + (size_t) row * w, confidencePlane + (size_t) row * confidenceRowStride, (size_t) w);
    }

    *width = w;
    *height = h;
    *timestampNs = depthTimestamp;
    _lastRecordedDepthTimestampNs = depthTimestamp;
    return true;
}

void VROARSessionARCore::checkDepthStall(bool hasDepth) {
    if (hasDepth) {
        _depthRestarts = 0;
    }
    std::shared_ptr<VROARCamera> camera = _currentFrame->getCamera();
    if (hasDepth || _depthRestarts >= kMaxDepthRestarts || !isDepthModeEnabled() ||
        _frontCameraEnabled || !camera || camera->getTrackingState() != VROARTrackingState::Normal) {
        _depthLost = false;
        return;
    }

    const VROVector3f position = camera->getPosition();
    if (!_depthLost) {
        _depthLost = true;
        _depthLastPosition = position;
        _depthMoved = 0;
        _depthMovedTimeMs = 0;
    }
    const double now = VROTimeCurrentMillis();
    if (_depthMovedTimeMs == 0) {
        // Along the path, since someone scanning mostly turns in place. Small steps are a still hand's
        // shake, large ones ARCore correcting its position.
        const float step = position.distance(_depthLastPosition);
        if (step > kDepthStallMinStep) {
            _depthLastPosition = position;
            _depthMoved += step < kDepthStallMovement ? step : 0;
        }
        if (_depthMoved > kDepthStallMovement) {
            _depthMovedTimeMs = now;
        }
        return;
    }

    // Twice as long after each restart that did not help
    if (now - _depthMovedTimeMs > kDepthStallMs * (1 << _depthRestarts)) {
        if (!_session->isDepthModeSupported(_depthMode)) {
            _depthRestarts = kMaxDepthRestarts;
            return;
        }
        pinfo("VROARSessionARCore: tracking but no depth, restarting it (%d of %d)",
              _depthRestarts + 1, kMaxDepthRestarts);
        _depthRestartDue = true;
        _depthRestarts++;
        _depthLost = false;
    }
}

void VROARSessionARCore::restartStalledDepth() {
    const double now = VROTimeCurrentMillis();
    if (_depthRestartDue) {
        _depthRestartDue = false;
        _session->setDepthMode(arcore::DepthMode::Disabled);
        _depthOnTimeMs = now + kDepthOffMs;
    } else if (_depthOnTimeMs > 0 && now > _depthOnTimeMs) {
        _depthOnTimeMs = 0;
        _session->setDepthMode(_depthMode);
    }
}

bool VROARSessionARCore::updateDepthTexture() {
    if (!isDepthModeEnabled()) {
        return false;
    }

    // Acquire depth image from ARCore
    arcore::Image *depthImage = nullptr;
    arcore::ImageRetrievalStatus status = _frame->acquireDepthImage(&depthImage);

    if (status != arcore::ImageRetrievalStatus::Success || depthImage == nullptr) {
        // pwarn("VROARSessionARCore: Failed to acquire depth image. Status: %d", (int)status);
        return false;
    }

    int width = depthImage->getWidth();
    int height = depthImage->getHeight();

    if (width <= 0 || height <= 0) {
        if (kDebugDepthTextureLogs) pwarn("VROARSessionARCore: Invalid depth image dimensions: %d x %d", width, height);
        delete depthImage;
        return false;
    }

    // Get depth data (16-bit depth in millimeters)
    const uint8_t *depthData = nullptr;
    int depthDataLength = 0;
    depthImage->getPlaneData(0, &depthData, &depthDataLength);

    int rowStride = depthImage->getPlaneRowStride(0);

    if (depthData == nullptr || depthDataLength <= 0) {
        if (kDebugDepthTextureLogs) pwarn("VROARSessionARCore: Invalid depth data. Length: %d", depthDataLength);
        delete depthImage;
        return false;
    }

    // Convert to float buffer
    int numPixels = width * height;
    if (_depthFloatBuffer.size() != numPixels) {
        _depthFloatBuffer.resize(numPixels);
    }

    float *floatData = _depthFloatBuffer.data();
    
    // Handle row stride (padding)
    if (rowStride > 0 && rowStride != width * 2) {
        for (int y = 0; y < height; y++) {
            const uint16_t *rowStart = reinterpret_cast<const uint16_t*>(depthData + y * rowStride);
            for (int x = 0; x < width; x++) {
                floatData[y * width + x] = (float)rowStart[x] * 0.001f;
            }
        }
    } else {
        // Optimized loop: direct pointer access (packed)
        const uint16_t *depthData16 = reinterpret_cast<const uint16_t*>(depthData);
        for (int i = 0; i < numPixels; i++) {
            floatData[i] = (float)depthData16[i] * 0.001f; // mm to meters
        }
    }

    // If texture doesn't exist, create it
    if (!_depthTexture || _depthTexture->getWidth() != width || _depthTexture->getHeight() != height) {
        pinfo("VROARSessionARCore: Creating new depth texture (size %d x %d)", width, height);
        std::shared_ptr<VROData> depthVROData = std::make_shared<VROData>(
            (void *)floatData, numPixels * sizeof(float), VRODataOwnership::Copy);
        std::vector<std::shared_ptr<VROData>> dataVec = { depthVROData };

        _depthTexture = std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                                      VROTextureFormat::R32F,
                                                      VROTextureInternalFormat::R32F,
                                                      false,
                                                      VROMipmapMode::None,
                                                      dataVec,
                                                      width, height,
                                                      std::vector<uint32_t>());
        
        _depthTexture->setMinificationFilter(VROFilterMode::Nearest);
        _depthTexture->setMagnificationFilter(VROFilterMode::Nearest);
        // Use Clamp which maps to GL_CLAMP_TO_EDGE for OpenGL ES compatibility
        _depthTexture->setWrapS(VROWrapMode::Clamp);
        _depthTexture->setWrapT(VROWrapMode::Clamp);
    } else {
        // Update existing texture
        std::shared_ptr<VRODriver> driver = _driver.lock();
        if (driver) {
            VROTextureSubstrate *substrate = _depthTexture->getSubstrate(0, driver, true);
            if (substrate) {
                // We need to cast to OpenGL substrate to access GL ID, or use a generic update method if available.
                // Since we are in VROARSessionARCore (Android specific), we can assume OpenGL.
                VROTextureSubstrateOpenGL *glSubstrate = (VROTextureSubstrateOpenGL *)substrate;
                std::pair<GLenum, GLuint> textureInfo = glSubstrate->getTexture();
                GLenum target = textureInfo.first;
                GLuint texId = textureInfo.second;
                
                glBindTexture(target, texId);
                glTexSubImage2D(target, 0, 0, 0, width, height, GL_RED, GL_FLOAT, floatData);
                glBindTexture(target, 0);
            } else {
                if (kDebugDepthTextureLogs) pwarn("VROARSessionARCore: Failed to get substrate for depth texture update");
            }
        } else {
            if (kDebugDepthTextureLogs) pwarn("VROARSessionARCore: Driver expired, cannot update depth texture");
        }
    }

    delete depthImage;
    return std::any_of(_depthFloatBuffer.begin(), _depthFloatBuffer.end(),
                       [](float depth) { return depth > 0; });
}

// Helper: create or update an R8 GPU texture with the given pixel data.
static void uploadR8Texture(std::shared_ptr<VROTexture> &texture,
                             const uint8_t *data, int dataLength,
                             int width, int height,
                             std::weak_ptr<VRODriver> driverWeak) {
    if (!texture || texture->getWidth() != width || texture->getHeight() != height) {
        auto vData = std::make_shared<VROData>((void *)data, dataLength, VRODataOwnership::Copy);
        std::vector<std::shared_ptr<VROData>> dataVec{ vData };
        std::vector<uint32_t> mipSizes;
        texture = std::make_shared<VROTexture>(
            VROTextureType::Texture2D, VROTextureFormat::R8, VROTextureInternalFormat::R8,
            false, VROMipmapMode::None,
            dataVec, width, height, mipSizes);
        texture->setMinificationFilter(VROFilterMode::Nearest);
        texture->setMagnificationFilter(VROFilterMode::Nearest);
        texture->setWrapS(VROWrapMode::Clamp);
        texture->setWrapT(VROWrapMode::Clamp);
    } else {
        std::shared_ptr<VRODriver> driver = driverWeak.lock();
        if (driver) {
            VROTextureSubstrate *substrate = texture->getSubstrate(0, driver, true);
            if (substrate) {
                VROTextureSubstrateOpenGL *glSubstrate = (VROTextureSubstrateOpenGL *)substrate;
                std::pair<GLenum, GLuint> texInfo = glSubstrate->getTexture();
                glBindTexture(texInfo.first, texInfo.second);
                glTexSubImage2D(texInfo.first, 0, 0, 0, width, height, GL_RED, GL_UNSIGNED_BYTE, data);
                glBindTexture(texInfo.first, 0);
            }
        }
    }
}

void VROARSessionARCore::updateSemanticTexture() {
    if (!_frame) {
        return;
    }

    // --- Acquire semantic label image ---
    arcore::Image *semanticImage = nullptr;
    if (_frame->acquireSemanticImage(&semanticImage) != arcore::ImageRetrievalStatus::Success
        || semanticImage == nullptr) {
        // Not yet available (normal for first few frames) — keep previous texture.
        return;
    }

    int width  = semanticImage->getWidth();
    int height = semanticImage->getHeight();
    if (width <= 0 || height <= 0) { delete semanticImage; return; }

    const uint8_t *rawLabel = nullptr;
    int dataLength = 0;
    semanticImage->getPlaneData(0, &rawLabel, &dataLength);
    if (!rawLabel || dataLength <= 0) { delete semanticImage; return; }

    // --- Acquire confidence image (always; used for alpha blend + optional threshold) ---
    arcore::Image *confImage = nullptr;
    const uint8_t *rawConf  = nullptr;
    int confLength           = 0;
    if (_frame->acquireSemanticConfidenceImage(&confImage) == arcore::ImageRetrievalStatus::Success
        && confImage != nullptr
        && confImage->getWidth() == width && confImage->getHeight() == height) {
        confImage->getPlaneData(0, &rawConf, &confLength);
        if (confLength != dataLength) rawConf = nullptr;
    }

    // --- Make mutable working copies ---
    // labelData: temporal-smoothed labels; confData: paired per-pixel confidence.
    std::vector<uint8_t> labelData(rawLabel, rawLabel + dataLength);
    std::vector<uint8_t> confData(dataLength, 255); // default full confidence when unavailable
    if (rawConf) {
        std::copy(rawConf, rawConf + dataLength, confData.begin());
    }

    // --- CPU confidence threshold: mask low-confidence pixels to unlabeled ---
    if (_semanticConfidenceThreshold > 0.0f && rawConf) {
        uint8_t threshold = (uint8_t)(_semanticConfidenceThreshold * 255.0f);
        for (int i = 0; i < dataLength; i++) {
            if (confData[i] < threshold) {
                labelData[i] = 0; // unlabeled
            }
        }
    }

    // --- Temporal holdout: suppress isolated label→unlabeled flicker ---
    // When a pixel was labeled on the previous frame but reads unlabeled now,
    // hold the previous label with a slightly decayed confidence. This eliminates
    // single-frame drop-outs at segmentation boundaries without adding latency
    // to genuine label changes (which remain unlabeled across multiple frames).
    if ((int)_prevSemanticData.size() == dataLength) {
        for (int i = 0; i < dataLength; i++) {
            if (labelData[i] == 0 && _prevSemanticData[i] != 0) {
                labelData[i] = _prevSemanticData[i];
                // Decay confidence slightly to signal the holdout state.
                confData[i]  = (uint8_t)(_prevConfidenceData[i] * 0.75f);
            }
        }
    }

    // Save smoothed buffers for the next frame.
    _prevSemanticData   = labelData;
    _prevConfidenceData = confData;

    delete semanticImage;
    if (confImage) { delete confImage; }

    // --- Upload label texture ---
    uploadR8Texture(_semanticTexture, labelData.data(), dataLength, width, height, _driver);

    // --- Upload confidence texture ---
    uploadR8Texture(_semanticConfidenceTexture, confData.data(), dataLength, width, height, _driver);
}
