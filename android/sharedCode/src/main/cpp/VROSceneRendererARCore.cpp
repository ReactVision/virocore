//
//  VROSceneRendererARCore.cpp
//  ViroRenderer
//
//  Created by Raj Advani on 9/27/178.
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

#include "VROSceneRendererARCore.h"

#include <android/log.h>
#include <assert.h>
#include <stdlib.h>
#include <cmath>
#include <random>
#include <VROTime.h>
#include <VROProjector.h>
#include <VROARHitTestResult.h>
#include <VROInputControllerAR.h>
#include "VROARCamera.h"
#include "arcore/VROARSessionARCore.h"
#include "arcore/VROARFrameARCore.h"
#include "arcore/VROARCameraARCore.h"

#include "VRODriverOpenGLAndroid.h"
#include "VROGVRUtil.h"
#include "VRONodeCamera.h"
#include "VROMatrix4f.h"
#include "VROViewport.h"
#include "VRORenderer.h"
#include "VROSurface.h"
#include "VRONode.h"
#include "VROARScene.h"
#include "VROInputControllerCardboard.h"
#include "VROAllocationTracker.h"
#include "VROInputControllerARAndroid.h"
#include "VROShaderModifier.h"
#include "VROShaderFactory.h"
#include "VROMaterial.h"
#include "VROUniform.h"

static VROVector3f const kZeroVector = VROVector3f();

#pragma mark - Setup

VROSceneRendererARCore::VROSceneRendererARCore(VRORendererConfiguration config,
                                               std::shared_ptr<gvr::AudioApi> gvrAudio) :
    _arcoreInstalled(false),
    _destroyed(false) {

    _driver = std::make_shared<VRODriverOpenGLAndroid>(gvrAudio);
    _session = std::make_shared<VROARSessionARCore>(_driver);

    // instantiate the input controller w/ viewport size (0,0) and update it later.
    std::shared_ptr<VROInputControllerAR> controller = std::make_shared<VROInputControllerARAndroid>(0, 0, _driver);

    _renderer = std::make_shared<VRORenderer>(config, controller);
    controller->setSession(_session);

    _pointOfView = std::make_shared<VRONode>();
    _pointOfView->setCamera(std::make_shared<VRONodeCamera>());
    _renderer->setPointOfView(_pointOfView);
}

VROSceneRendererARCore::~VROSceneRendererARCore() {
    // Ensure cleanup happens even if onDestroy wasn't called
    if (!_destroyed) {
        onDestroy();
    }
}

#pragma mark - Rendering

void VROSceneRendererARCore::initGL() {

}

GLuint VROSceneRendererARCore::getCameraTextureId() const {
    return _session->getCameraTextureId();
}

void VROSceneRendererARCore::setARCoreSession(arcore::Session *session) {
    _arcoreInstalled = true;
    _session->setARCoreSession(session, getFrameSynchronizer());
}

void VROSceneRendererARCore::onDrawFrame() {
    if (_destroyed) {
        return;
    }

    if (_arcoreInstalled) {
        renderFrame();
    } else {
        renderNothing();
    }

    ++_frame;
    ALLOCATION_TRACKER_PRINT();
}

void VROSceneRendererARCore::renderFrame() {
    /*
     Setup GL state.
     */
    glEnable(GL_DEPTH_TEST);
    _driver->setCullMode(VROCullMode::Back);

    // Attempt to initialize the ARSession if we have not yet done so.
    VROViewport viewport(0, 0, _surfaceSize.width, _surfaceSize.height);
    bool backgroundNeedsReset = false;
    if (_sceneController) {
        if (!_cameraBackground) {
            initARSession(viewport, _sceneController->getScene());
            backgroundNeedsReset = true;
        }
    }

    // If the ARSession is not yet ready, render black
    if (!_session->isReady()){
        renderWaitingForTracking(viewport);
        return;
    }

    _session->setViewport(viewport);
    std::unique_ptr<VROARFrame> &frame = _session->updateFrame();
    updateARBackground(frame, backgroundNeedsReset);

    // Notify the current ARScene with the ARCamera's tracking state.
    const std::shared_ptr<VROARCamera> camera = frame->getCamera();
    if (_sceneController) {
        std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(_sceneController->getScene());
        passert_msg (arScene != nullptr, "AR View requires an AR Scene!");
        // Normal is reported at once; Unavailable only after it has lasted a few frames,
        // so a brief tracking drop does not reach the app as a flicker (viro#568).
        VROARTrackingState trackingState = camera->getTrackingState();
        if (trackingState == VROARTrackingState::Normal) {
            _unavailableFrames = 0;
        } else {
            ++_unavailableFrames;
        }
        if (trackingState == VROARTrackingState::Normal ||
            _unavailableFrames >= kUnavailableFramesBeforeReport) {
            arScene->setTrackingState(trackingState,
                                      camera->getLimitedTrackingStateReason(), false);
        }
    }

    /*
     If we attempt to get the projection matrix from the session before tracking has
     resumed (even if the session itself has been resumed) we'll get a SessionPausedException.
     Protect against this by not accessing the session until tracking is operational.
     */
    if (camera->getTrackingState() == VROARTrackingState::Normal) {
        renderWithTracking(camera, frame, viewport);
    } else {
        renderWaitingForTracking(viewport);
    }
}

void VROSceneRendererARCore::updateARBackground(std::unique_ptr<VROARFrame> &frame,
                                                bool forceReset) {
    // Check if occlusion mode has changed - if so, force update
    VROOcclusionMode currentOcclusionMode = _session->getOcclusionMode();
    bool occlusionModeChanged = (currentOcclusionMode != _lastOcclusionMode);
    if (occlusionModeChanged) {
        _lastOcclusionMode = currentOcclusionMode;
        forceReset = true;
    }

    bool isFrontCamera = std::dynamic_pointer_cast<VROARSessionARCore>(_session)->isFrontCameraEnabled();
    bool cameraSwitchPending = (isFrontCamera != _lastFrontCameraEnabled);
    if (cameraSwitchPending) {
        forceReset = true;
    }

    bool geometryChanged = ((VROARFrameARCore *) frame.get())->hasDisplayGeometryChanged();
    float zoom = ((VROARFrameARCore *) frame.get())->getZoom();
    if (zoom != _lastCameraZoom) {
        geometryChanged = true;
    }

    if (forceReset || geometryChanged) {
        VROVector3f BL, BR, TL, TR;
        ((VROARFrameARCore *)frame.get())->getBackgroundTexcoords(&BL, &BR, &TL, &TR);

        bool anyNaN = std::isnan(BL.x) || std::isnan(BL.y) || std::isnan(TL.x) || std::isnan(TL.y) ||
                      std::isnan(BR.x) || std::isnan(BR.y) || std::isnan(TR.x) || std::isnan(TR.y);

        if (!anyNaN) {
            // Cache back camera texcoords — used as fallback for front camera since
            // ArFrame_transformCoordinates2d always returns NaN in Augmented Faces mode.
            if (!isFrontCamera) {
                _lastBackBL = BL; _lastBackBR = BR;
                _lastBackTL = TL; _lastBackTR = TR;
                _hasBackTexcoords = true;
            }
        } else if (isFrontCamera) {
            // Front camera (Augmented Faces) always returns NaN from transformCoordinates2d.
            // Derive correct texcoords by inverting X on back camera values.
            VROVector3f baseBL, baseBR, baseTL, baseTR;
            if (_hasBackTexcoords) {
                baseBL = _lastBackBL; baseBR = _lastBackBR;
                baseTL = _lastBackTL; baseTR = _lastBackTR;
            } else {
                baseBL = VROVector3f(1.0f, 1.0f, 0); baseBR = VROVector3f(1.0f, 0.0f, 0);
                baseTL = VROVector3f(0.0f, 1.0f, 0); baseTR = VROVector3f(0.0f, 0.0f, 0);
            }
            BL = baseBL; BL.x = 1.0f - BL.x;
            BR = baseBR; BR.x = 1.0f - BR.x;
            TL = baseTL; TL.x = 1.0f - TL.x;
            TR = baseTR; TR.x = 1.0f - TR.x;
            __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                "updateARBackground: front fallback BL(%.3f,%.3f) TL(%.3f,%.3f) hasBack=%d",
                BL.x, BL.y, TL.x, TL.y, _hasBackTexcoords ? 1 : 0);
        } else if (_hasBackTexcoords) {
            // Back camera returning NaN after switching from front camera — ARCore takes
            // several frames to settle after the session reconfigure. Use cached values.
            BL = _lastBackBL; BR = _lastBackBR;
            TL = _lastBackTL; TR = _lastBackTR;
            __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                "updateARBackground: back NaN fallback BL(%.3f,%.3f) TL(%.3f,%.3f)",
                BL.x, BL.y, TL.x, TL.y);
        } else {
            return;
        }

        __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
            "setTextureCoordinates [%s]: BL(%.3f,%.3f) TL(%.3f,%.3f) BR(%.3f,%.3f) TR(%.3f,%.3f)",
            isFrontCamera ? "FRONT" : "BACK",
            BL.x, BL.y, TL.x, TL.y, BR.x, BR.y, TR.x, TR.y);
        VROARFrameARCore::zoomTexcoords(zoom, &BL, &BR, &TL, &TR);
        _cameraBackground->setTextureCoordinates(BL, BR, TL, TR);
        _lastCameraZoom = zoom;
        _lastFrontCameraEnabled = isFrontCamera;

        if (!_sceneController->getScene()->getRootNode()->getBackground()) {
            _sceneController->getScene()->getRootNode()->setBackground(_cameraBackground);
        }
    }

    // Always update occlusion settings if occlusion mode changed, even if geometry didn't change
    if (occlusionModeChanged || forceReset || geometryChanged) {
        updateBackgroundOcclusion(frame);
    }
}

void VROSceneRendererARCore::updateBackgroundOcclusion(std::unique_ptr<VROARFrame> &frame) {
    std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];
    VROOcclusionMode occlusionMode = _session->getOcclusionMode();

    // Check if we have depth data available
    bool hasDepth = frame->hasDepthData();
    std::shared_ptr<VROTexture> depthTexture = hasDepth ? frame->getDepthTexture() : nullptr;

    bool shouldApplyOcclusionRendering =
        (occlusionMode == VROOcclusionMode::DepthBased ||
         occlusionMode == VROOcclusionMode::PeopleOnly) && depthTexture != nullptr;

    if (shouldApplyOcclusionRendering) {
        // Enable depth writing so virtual objects can be occluded
        material->setWritesToDepthBuffer(true);

        // Set the depth texture as a secondary texture on the material
        // The shader modifier will sample this texture via ao_map
        material->getAmbientOcclusion().setTexture(depthTexture);

        // Add the occlusion shader modifier if not already added
        if (!_occlusionModifierAdded) {
            std::shared_ptr<VROShaderModifier> occlusionModifier = VROShaderFactory::createOcclusionDepthModifier();
            material->addShaderModifier(occlusionModifier);
            _occlusionModifierAdded = true;
        }
    } else {
        // Disable depth writing when occlusion is off (includes DepthOnly mode)
        material->setWritesToDepthBuffer(false);
    }
}

void VROSceneRendererARCore::renderWithTracking(const std::shared_ptr<VROARCamera> &camera,
                                                const std::unique_ptr<VROARFrame> &frame,
                                                VROViewport viewport) {
    VROFieldOfView fov;
    VROMatrix4f projection = camera->getProjection(viewport, kZNear, _renderer->getFarClippingPlane(), &fov);
    VROMatrix4f rotation = camera->getRotation();
    VROVector3f position = camera->getPosition();

    /*
     Set up occlusion depth texture if occlusion is enabled.
     */
    VROOcclusionMode occlusionMode = _session->getOcclusionMode();
    std::shared_ptr<VROTexture> depthTexture = nullptr;
    VROMatrix4f depthTransform = VROMatrix4f::identity();

    if (occlusionMode != VROOcclusionMode::Disabled && frame->hasDepthData()) {
        depthTexture = frame->getDepthTexture();

        // Ensure the depth texture is uploaded to GPU before rendering
        // This is critical - without this, the texture exists but contains no data on GPU
        if (depthTexture && !depthTexture->isHydrated()) {
            depthTexture->prewarm(_driver);
        }

        // Calculate the transform from Screen UV to Depth Texture UV
        // We use the background texture coordinates which match the camera image orientation
        VROVector3f BL, BR, TL, TR;
        ((VROARFrameARCore *)frame.get())->getBackgroundTexcoords(&BL, &BR, &TL, &TR);
        VROARFrameARCore::zoomTexcoords(((VROARFrameARCore *)frame.get())->getZoom(), &BL, &BR, &TL, &TR);

        // Construct affine transform:
        // (0,0) -> TL
        // (1,0) -> TR
        // (0,1) -> BL
        float m[16];
        m[0] = TR.x - TL.x;  m[4] = BL.x - TL.x;  m[8] = 0;  m[12] = TL.x;
        m[1] = TR.y - TL.y;  m[5] = BL.y - TL.y;  m[9] = 0;  m[13] = TL.y;
        m[2] = 0;            m[6] = 0;            m[10]= 1;  m[14] = 0;
        m[3] = 0;            m[7] = 0;            m[11]= 0;  m[15] = 1;

        depthTransform = VROMatrix4f(m);
    }

    /*
     Render the 3D scene.
     */
    _renderer->moveDevicePointOfView(_pointOfView, position);
    _renderer->prepareFrame(_frame, viewport, fov, rotation, projection, _driver);

    // Set occlusion info on the render context
    _renderer->setOcclusionMode(occlusionMode);
    _renderer->setDepthTexture(depthTexture);
    _renderer->setDepthTextureTransform(depthTransform);

    // Expose live camera feed to shader modifiers via 'camera_texture' sampler
    _renderer->setCameraBackgroundTexture(_session->getCameraBackgroundTexture());
    _renderer->setCameraImageTransform(frame->getViewportToCameraImageTransform());

    // Expose semantic segmentation texture to shader modifiers via 'semantic_texture' sampler
    _renderer->setSemanticTexture(_session->getSemanticTexture());
    // Confidence texture for alpha-blend semantic masking (smooth edges at boundaries).
    _renderer->setSemanticConfidenceTexture(_session->getSemanticConfidenceTexture());
    // Semantic texture is in camera image space (GL convention, y=0 bottom) — same transform
    // as camera background. No additional flip needed on Android.
    _semanticTextureTransform = frame->getViewportToCameraImageTransform();
    _renderer->setSemanticTextureTransform(_semanticTextureTransform);
    _lastViewport = viewport;

    // Update semantic debug overlay on camera background (add/remove modifier as needed).
    updateBackgroundSemanticsDebug();

    _renderer->renderEye(VROEyeType::Monocular, _renderer->getLookAtMatrix(), projection, viewport, _driver);
    _renderer->renderHUD(VROEyeType::Monocular, VROMatrix4f::identity(), projection, _driver);
    _renderer->endFrame(_driver);

    /*
     Notify scene of the updated ambient light estimates
     */
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(_session->getScene());
    scene->updateAmbientLight(frame->getAmbientLightIntensity(), frame->getAmbientLightColor());

    /*
     Notify the scene once ARCore depth first becomes available, so the app knows hit
     tests can now return DepthPoints. notifyDepthReady() is one-shot.
     */
    if (frame->hasDepthData()) {
        scene->notifyDepthReady();
    }
}

void VROSceneRendererARCore::setSemanticDebugEnabled(bool enabled) {
    _semanticDebugEnabled = enabled;
    // Modifier is added/removed on the next frame in updateBackgroundSemanticsDebug.
}

void VROSceneRendererARCore::setSemanticConfidenceThreshold(float threshold) {
    _session->setSemanticConfidenceThreshold(threshold);
}

void VROSceneRendererARCore::updateBackgroundSemanticsDebug() {
    if (!_cameraBackground) { return; }
    std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];

    if (_semanticDebugEnabled) {
        if (!_semanticDebugModifierAdded) {
            _semanticDebugModifier = VROShaderFactory::createSemanticDebugModifier();

            std::weak_ptr<VROSceneRendererARCore> weakSelf = shared_from_this();
            _semanticDebugModifier->setUniformBinder("ar_viewport_size", VROShaderProperty::Vec3,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    auto strongSelf = weakSelf.lock();
                    if (strongSelf) {
                        VROViewport vp = strongSelf->_lastViewport;
                        uniform->setVec3({(float)vp.getWidth(), (float)vp.getHeight(), 0.0f});
                    }
                });

            _semanticDebugModifier->setUniformBinder("ar_semantic_texture_transform", VROShaderProperty::Mat4,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    auto strongSelf = weakSelf.lock();
                    if (strongSelf) {
                        uniform->setMat4(strongSelf->_semanticTextureTransform);
                    }
                });

            material->addShaderModifier(_semanticDebugModifier);
            _semanticDebugModifierAdded = true;
        }
    } else {
        if (_semanticDebugModifierAdded && _semanticDebugModifier) {
            material->removeShaderModifier(_semanticDebugModifier);
            _semanticDebugModifier.reset();
            _semanticDebugModifierAdded = false;
        }
    }
}

void VROSceneRendererARCore::renderWaitingForTracking(VROViewport viewport) {
    /*
     Render black while waiting for the AR session to initialize.
     */
    VROFieldOfView fov = _renderer->computeUserFieldOfView(viewport.getWidth(), viewport.getHeight());
    VROMatrix4f projection = fov.toPerspectiveProjection(kZNear, _renderer->getFarClippingPlane());

    _renderer->prepareFrame(_frame, viewport, fov, VROMatrix4f::identity(), projection, _driver);
    _renderer->renderEye(VROEyeType::Monocular, _renderer->getLookAtMatrix(), projection, viewport, _driver);
    _renderer->renderHUD(VROEyeType::Monocular, VROMatrix4f::identity(), projection, _driver);
    _renderer->endFrame(_driver);
}

void VROSceneRendererARCore::renderNothing() {
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

void VROSceneRendererARCore::initARSession(VROViewport viewport, std::shared_ptr<VROScene> scene) {
    // Create the background surface
    _cameraBackground = VROSurface::createSurface(viewport.getX() + viewport.getWidth() / 2.0,
                                                  viewport.getY() + viewport.getHeight() / 2.0,
                                                  viewport.getWidth(), viewport.getHeight(),
                                                  0, 0, 1, 1);
    _cameraBackground->setScreenSpace(true);
    _cameraBackground->setName("Camera");

    // Initialize the background texture in the session
    _session->initCameraTexture(_driver);

    // Assign the background texture to the background surface
    std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];
    material->setLightingModel(VROLightingModel::Constant);
    material->getDiffuse().setTexture(_session->getCameraBackgroundTexture());
    material->setWritesToDepthBuffer(false);
    material->setNeedsToneMapping(false);

    // If occlusion rendering mode is already set, add the shader modifier now
    // Note: DepthOnly does NOT apply occlusion rendering, so skip modifier for it
    VROOcclusionMode occlusionMode = _session->getOcclusionMode();
    if (occlusionMode == VROOcclusionMode::DepthBased || occlusionMode == VROOcclusionMode::PeopleOnly) {
        std::shared_ptr<VROShaderModifier> occlusionModifier = VROShaderFactory::createOcclusionDepthModifier();
        material->addShaderModifier(occlusionModifier);
        _occlusionModifierAdded = true;
    }

    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(scene);
    passert_msg (arScene != nullptr, "AR View requires an AR Scene!");
    arScene->setDriver(_driver);
    arScene->setARSession(_session);

    _session->setScene(scene);
    _session->setViewport(viewport);
    _session->setDelegate(arScene->getSessionDelegate());
    _session->run();

    arScene->addNode(_pointOfView);
}

/*
 Update render sizes as the surface changes.
 */
void VROSceneRendererARCore::onSurfaceChanged(jobject surface, VRO_INT width, VRO_INT height) {
    VROThreadRestricted::setThread(VROThreadName::Renderer);

    _surfaceSize.width = width;
    _surfaceSize.height = height;

    if (_cameraBackground) {
        _cameraBackground->setX(width / 2.0);
        _cameraBackground->setY(height / 2.0);
        _cameraBackground->setWidth(width);
        _cameraBackground->setHeight(height);
    }

    std::shared_ptr<VROInputControllerARAndroid> inputControllerAR =
            std::dynamic_pointer_cast<VROInputControllerARAndroid>(_renderer->getInputController());

    if (inputControllerAR) {
        inputControllerAR->setViewportSize(width, height);
    }
}

void VROSceneRendererARCore::onTouchEvent(int action, float x, float y) {
    std::shared_ptr<VROInputControllerBase> baseController = _renderer->getInputController();
    std::shared_ptr<VROInputControllerARAndroid> arTouchController
            = std::dynamic_pointer_cast<VROInputControllerARAndroid>(baseController);
    arTouchController->onTouchEvent(action, x, y);
}

void VROSceneRendererARCore::onPinchEvent(int pinchState, float scaleFactor,
                                          float viewportX, float viewportY) {
    std::shared_ptr<VROInputControllerBase> baseController = _renderer->getInputController();
    std::shared_ptr<VROInputControllerARAndroid> arTouchController
            = std::dynamic_pointer_cast<VROInputControllerARAndroid>(baseController);
    arTouchController->onPinchEvent(pinchState, scaleFactor, viewportX, viewportY);
}

void VROSceneRendererARCore::onRotateEvent(int rotateState, float rotateRadians, float viewportX,
                                           float viewportY) {
    std::shared_ptr<VROInputControllerBase> baseController = _renderer->getInputController();
    std::shared_ptr<VROInputControllerARAndroid> arTouchController
            = std::dynamic_pointer_cast<VROInputControllerARAndroid>(baseController);
    arTouchController->onRotateEvent(rotateState, rotateRadians, viewportX, viewportY);
}

void VROSceneRendererARCore::onSurfaceDestroyed() {
    // Called when the EGL context was lost (e.g. Android killed it after 5+ min background).
    // The old context and all its GL objects (textures, VAOs, FBOs) are gone.
    // Reset the pieces that guard against double-initialization so that the next renderFrame()
    // after the new context is created starts fresh:
    //
    //  1. _cameraBackground: nulling this causes renderFrame() to call initARSession() again,
    //     which will allocate a fresh camera OES texture in the new context.
    //
    //  2. session camera texture ID: must be reset to 0 so that onResume() doesn't try to
    //     call ArSession_resume() with the stale OES texture name (which no longer exists in
    //     the new context), and so that initCameraTexture() allocates a new GL texture rather
    //     than reusing the dead one.
    //
    // We do NOT call deleteGL() or any GL API here — the old context is already gone and the
    // new context is now active; calling gl*Delete on old IDs would be a no-op at best and
    // could corrupt the new context's namespace at worst.
    pinfo("VROSceneRendererARCore: EGL context lost — resetting AR session GL state");
    _cameraBackground.reset();
    if (_session) {
        _session->invalidateCameraTexture();
    }
    // Also clear the occlusionModifierAdded flag so it gets re-evaluated with the new background.
    _occlusionModifierAdded = false;
}

void VROSceneRendererARCore::onPause() {
    _session->pause();
    // onDestroy() may run before the render thread gets here, and resets both.
    std::weak_ptr<VRORenderer> renderer_w = _renderer;
    std::weak_ptr<VRODriverOpenGLAndroid> driver_w = _driver;

    VROPlatformDispatchAsyncRenderer([renderer_w, driver_w] {
        std::shared_ptr<VRORenderer> renderer = renderer_w.lock();
        std::shared_ptr<VRODriverOpenGLAndroid> driver = driver_w.lock();
        if (!renderer || !driver) {
            return;
        }
        renderer->getInputController()->onPause();
        driver->pause();
    });
}

void VROSceneRendererARCore::onResume() {
    // Only resume the AR session here if the camera OES texture has already been
    // initialized (i.e. getCameraTextureId() != 0).  run() will re-register the
    // texture with ARCore before calling ArSession_resume(), satisfying the ARCore
    // requirement after every pause/resume cycle.
    //
    // If the texture hasn't been created yet (e.g. AR→AR transition where a new
    // VROSceneRendererARCore was just constructed), we must NOT resume here.
    // ArSession_resume() would open the camera hardware with no OES texture registered,
    // causing a Mali EGL image allocation failure and a permanently frozen camera feed.
    // In that case initARSession() (called from the first renderFrame()) will call
    // initCameraTexture() followed by run() in the correct order.
    if (_session->getCameraTextureId() != 0) {
        _session->run();
    }

    // As in onPause(): both may be gone by then.
    std::weak_ptr<VRORenderer> renderer_w = _renderer;
    std::weak_ptr<VRODriverOpenGLAndroid> driver_w = _driver;

    VROPlatformDispatchAsyncRenderer([renderer_w, driver_w] {
        std::shared_ptr<VRORenderer> renderer = renderer_w.lock();
        std::shared_ptr<VRODriverOpenGLAndroid> driver = driver_w.lock();
        if (!renderer || !driver) {
            return;
        }
        renderer->getInputController()->onResume();
        driver->resume();
    });
}

void VROSceneRendererARCore::onDestroy() {
    if (_destroyed) {
        return;
    }
    _destroyed = true;

    // Pause the AR session
    if (_session) {
        _session->pause();
    }

    // Reset camera background surface to release texture
    _cameraBackground.reset();

    // Clean up scene controller and its resources
    if (_sceneController) {
        if (_sceneController->getScene()) {
            _sceneController->getScene()->getRootNode()->deleteGL();
        }
        _sceneController.reset();
    }

    // Reset point of view
    _pointOfView.reset();

    // Reset renderer (releases GPU resources, frame synchronizer, etc.)
    _renderer.reset();

    // Reset AR session (triggers its destructor which cleans up ARCore)
    _session.reset();

    // Reset driver LAST as other objects depend on it
    _driver.reset();
}

void VROSceneRendererARCore::setVRModeEnabled(bool enabled) {

}

void VROSceneRendererARCore::setSceneController(std::shared_ptr<VROSceneController> sceneController) {
    _sceneController = sceneController;

    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(sceneController->getScene());
    passert_msg(arScene != nullptr, "[Viro] AR requires using ARScene");

    // Detection types default to empty. This way we can use the default specified by VROARScene,
    // and only override that value is detectionTypes are explicitly set here in the VROARSceneRenderer
    if (!_detectionTypes.empty()) {
        arScene->setAnchorDetectionTypes(_detectionTypes);
    }
    VROSceneRenderer::setSceneController(sceneController);

    // Reset the camera background for the new scene
    _cameraBackground.reset();
}

void VROSceneRendererARCore::setSceneController(std::shared_ptr<VROSceneController> sceneController, float seconds,
                        VROTimingFunctionType timingFunction) {

    _sceneController = sceneController;
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(sceneController->getScene());
    passert_msg(arScene != nullptr, "[Viro] AR requires using ARScene");

    // Detection types default to empty. This way we can use the default specified by VROARScene,
    // and only override that value is detectionTypes are explicitly set here in the VROARSceneRenderer
    if (!_detectionTypes.empty()) {
        arScene->setAnchorDetectionTypes(_detectionTypes);
    }
    VROSceneRenderer::setSceneController(sceneController, seconds, timingFunction);

    // Reset the camera background for the new scene
    _cameraBackground.reset();
}

std::vector<std::shared_ptr<VROARHitTestResult>> VROSceneRendererARCore::performARHitTest(float x, float y) {
    int viewportArr[4] = {0, 0, _surfaceSize.width, _surfaceSize.height};

    std::unique_ptr<VROARFrame> &frame = _session->getLastFrame();
    if (frame && x >= 0 && x <= viewportArr[2] && y >= 0 && y <= viewportArr[3]) {
        return frame->hitTest(x, y, { VROARHitTestResultType::ExistingPlaneUsingExtent,
                                      VROARHitTestResultType::ExistingPlane,
                                      VROARHitTestResultType::EstimatedHorizontalPlane,
                                      VROARHitTestResultType::FeaturePoint });
    };
    return {};
}

std::vector<std::shared_ptr<VROARHitTestResult>> VROSceneRendererARCore::performARHitTest(VROVector3f rayOrigin, VROVector3f rayDestination) {
    std::unique_ptr<VROARFrame> &frame = _session->getLastFrame();
    if (frame) {
        return frame->hitTestRay(&rayOrigin, &rayDestination, { VROARHitTestResultType::ExistingPlaneUsingExtent,
                                                           VROARHitTestResultType::ExistingPlane,
                                                           VROARHitTestResultType::EstimatedHorizontalPlane,
                                                           VROARHitTestResultType::FeaturePoint });
    } else {
        return {};
    }
}

std::vector<std::shared_ptr<VROARHitTestResult>> VROSceneRendererARCore::performARHitTest(VROVector3f ray) {
    VROVector3f cameraForward = getRenderer()->getCamera().getForward();
    if (cameraForward.dot(ray) <= 0) {
        return {};
    }

    VROVector3f worldPoint = getRenderer()->getCamera().getPosition() + ray.normalize();
    VROVector3f screenPoint = _renderer->projectPoint(worldPoint);
    return performARHitTest(screenPoint.x, screenPoint.y);
}

void VROSceneRendererARCore::setDisplayGeometry(int rotation, int width, int height) {
    _session->setDisplayGeometry((VROARDisplayRotation) rotation, width, height);
}

void VROSceneRendererARCore::setCameraAutoFocusEnabled(bool enabled) {
    _session->setAutofocus(enabled);
}

bool VROSceneRendererARCore::isCameraAutoFocusEnabled() {
    return _session->isCameraAutoFocusEnabled();
}

void VROSceneRendererARCore::setAnchorDetectionTypes(std::set<VROAnchorDetection> types) {
    _detectionTypes = types;

    if (_sceneController) {
        std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(_sceneController->getScene());
        if (scene) {
            scene->setAnchorDetectionTypes(_detectionTypes);
        }
    }
}

void VROSceneRendererARCore::enableTracking(bool shouldTrack) {

}


