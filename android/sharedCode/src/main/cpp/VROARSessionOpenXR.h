// VROARSessionOpenXR.h
// ViroRenderer
//
// Mixed-Reality AR session for Meta Quest via OpenXR. Mirrors the shape of
// VROARSessionARCore / VROARSessionARKit, but is driven by OpenXR vendor /
// cross-vendor MR extensions instead of an ARCore/ARKit frame.
//
// Two plane sources are supported, whichever the runtime exposes:
//   1. XR_EXT_plane_detection  — cross-vendor real-time plane detection.
//   2. XR_FB_scene + XR_FB_spatial_entity(_query) — Meta's room model captured
//      once via Space Setup (floor/walls/ceiling/desk as 2D bounded entities).
//      This is what Quest's runtime actually implements today.
//
// Either way each plane becomes a VROARPlaneAnchor fed through the standard
// VROARSession anchor → delegate pipeline (anchorWasDetected / anchorWillUpdate /
// anchorDidUpdate / anchorWasRemoved), so the existing JNI → ARScene.Listener →
// JS (onAnchorFound / ViroARPlane) path is reused unchanged.
//
// The renderer (VROSceneRendererOpenXR) owns one instance, initialises it once
// the XrSession + reference space exist, calls updateFrame() each frame, and
// forwards FB spatial-query events via onSpatialEvent().
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#ifndef ANDROID_VROARSESSIONOPENXR_H
#define ANDROID_VROARSESSIONOPENXR_H

#include <map>
#include <functional>
#include <mutex>
#include <memory>
#include <chrono>
#include <vector>

#include "VROARSession.h"
#include "VROARPlaneAnchor.h"
#include "VROARHitTestResult.h"

#include <openxr/openxr.h>

class VROARFrame;

class VROARSessionOpenXR : public VROARSession,
                           public std::enable_shared_from_this<VROARSessionOpenXR> {
public:

    VROARSessionOpenXR();
    virtual ~VROARSessionOpenXR();

    // ── OpenXR-specific lifecycle (called by VROSceneRendererOpenXR) ───────────
    /*
     Load XR_EXT_plane_detection entry points and create the plane detector.
     Returns false if the extension or detector is unavailable. `baseSpace` is the
     reference space plane poses are reported in (pass the renderer's stage space).
     */
    bool initPlaneDetection(XrInstance instance, XrSession session, XrSpace baseSpace);

    /*
     Load XR_FB_scene / XR_FB_spatial_entity(_query) entry points. Returns false if
     unavailable. Safe to call alongside initPlaneDetection(); whichever the runtime
     supports drives updateFrame().
     */
    bool initSceneDetection(XrInstance instance, XrSession session, XrSpace baseSpace);

    // ── Space Setup (XR_FB_scene_capture) ──────────────────────────────────────
    /*
     What a Space Setup request came to. The values cross JNI as ints
     (com.viro.core.SpaceSetupListener), so they are fixed.
     */
    enum class SceneCaptureStatus : int {
        Completed   = 0,  // the completion event carried XR_SUCCESS
        Failed      = 1,  // the call or the completion event carried another XrResult
        Unsupported = 2,  // no XR_FB_scene_capture, or no session
        Busy        = 3,  // a request from this session is already waiting
    };
    using SceneCaptureCallback = std::function<void(SceneCaptureStatus status, int xrResult)>;

    /*
     Load xrRequestSceneCaptureFB. Call after initSceneDetection(), and only when
     the renderer enabled XR_FB_scene_capture at instance creation: the runtime
     refuses the function otherwise. Returns false if it could not be loaded.
     */
    bool initSceneCapture();

    /* True when a Space Setup request can be made. */
    bool supportsSceneCapture() const {
        return _pfnRequestSceneCapture != nullptr && _session != XR_NULL_HANDLE;
    }

    /*
     Ask Horizon OS to run Space Setup. The callback is answered exactly once:
     at once with Unsupported, Busy or Failed (the call itself failed), or later
     from onSpatialEvent() when XR_TYPE_EVENT_DATA_SCENE_CAPTURE_COMPLETE_FB
     arrives, or with Failed and XR_ERROR_SESSION_LOST if the session is torn
     down first. The callback is held by value (strongly) until then. When the
     request completes the room is queried again on the next frame rather than
     at the next 5 s tick, so new planes reach the scene at once. Render thread.
     */
    void requestSceneCapture(SceneCaptureCallback callback);

    /* Answer a waiting Space Setup request with Failed and `reason`, if there is one. */
    void abandonSceneCapture(XrResult reason);

    /* True if either plane source initialised. */

    /*
     Load XR_ANDROID_trackables entry points and create a plane tracker. Returns false
     if the extension or tracker is unavailable. Android XR tracks planes continuously
     and reports them in `baseSpace`; they feed the same anchor pipeline as the other
     two sources.
     */
    bool initTrackablePlanes(XrInstance instance, XrSession session, XrSpace baseSpace);

    /* True if any plane source initialised. */
    bool hasPlaneSource() const {
        return _planeDetector != XR_NULL_HANDLE || _sceneAvailable ||
               _trackablePlaneTracker != XR_NULL_HANDLE;
    }

    /* Predicted display time for the current frame — set before updateFrame(). */
    void setDisplayTime(XrTime displayTime) { _displayTime = displayTime; }

    /* Mid-eye position in the base space, for the order planes are handed over in. */
    void setHeadPosition(VROVector3f position) { _headPosition = position; }

    /* Forward FB spatial-query events (polled by the renderer's xrPollEvent loop). */
    void onSpatialEvent(const XrEventDataBuffer &event);

    /*
     The base space moves at `changeTime` (a recentre moves LOCAL). Room planes are
     otherwise located only when first found, so they are located again once it
     has moved, and what sits on them stays on the real surface.
     */
    void onBaseSpaceChangePending(XrTime changeTime);

    /* The renderer replaced the base space (an app's recentre): room planes are located again in it. */
    void replaceBaseSpace(XrSpace baseSpace);

    /*
     Where the head was at a CLOCK_MONOTONIC time, in the session's world:
     out = [qx, qy, qz, qw, px, py, pz]. Set by the renderer, which owns the
     spaces; recording uses it to pose passthrough camera frames.
     */
    void setHeadLocator(std::function<bool(int64_t, float *)> locator) {
        std::lock_guard<std::mutex> lock(_headLocatorMutex);
        _headLocator = std::move(locator);
    }
    bool locateHeadAtMonotonicNs(int64_t monotonicNs, float out[7]) {
        std::lock_guard<std::mutex> lock(_headLocatorMutex);
        return _headLocator && _headLocator(monotonicNs, out);
    }

    // ── Hit testing ────────────────────────────────────────────────────────────
    /*
     Ray-vs-plane hit test against the planes this session already tracks, done in
     software. The Meta runtime exposes no hit-test extension — Android XR has
     XR_ANDROID_hit_test and Quest does not — so rather than wait for one, the test
     runs against the room model that Space Setup already gave us and that
     buildPlaneFromSpace() already parses into VROARPlaneAnchors.

     `rayOrigin` and `rayDirection` are in the reference space the plane poses are
     reported in, which is the renderer's stage space; `rayDirection` need not be
     normalized. Hits are bounded by each plane's extent, so a controller pointing
     past the end of a desk misses it rather than landing on its infinite plane.

     Results are sorted nearest-first, so callers placing content can take front().
     Empty when no plane source initialised or nothing was hit.
     */
    std::vector<std::shared_ptr<VROARHitTestResult>>
    performARHitTest(VROVector3f rayOrigin, VROVector3f rayDirection) const;

    // ── Shared coordinate frame (CL-H) ─────────────────────────────────────────
    bool rvSupportsSharedFrame() override;
    void rvCreateSharedFrame(
        std::string groupId,
        std::function<void(bool, std::string, std::string, std::string)> callback) override;
    void rvJoinSharedFrame(
        std::string groupId,
        std::function<void(bool, std::string, std::string, std::string)> callback) override;

    /* Tear down detectors. Call from the renderer's destroySession(). */
    void destroyPlaneDetector();

    // ── VROARSession: implemented ──────────────────────────────────────────────
    void setDelegate(std::shared_ptr<VROARSessionDelegate> delegate) override;
    void addAnchor(std::shared_ptr<VROARAnchor> anchor) override;
    void removeAnchor(std::shared_ptr<VROARAnchor> anchor) override;
    void updateAnchor(std::shared_ptr<VROARAnchor> anchor) override;
    std::unique_ptr<VROARFrame> &updateFrame() override;
    std::unique_ptr<VROARFrame> &getLastFrame() override { return _currentFrame; }
    bool isReady() const override { return hasPlaneSource(); }

    // ── VROARSession: no-ops / not supported at this phase ─────────────────────
    void setTrackingType(VROTrackingType type) override {}
    void run() override {}
    void pause() override {}
    void resetSession(bool resetTracking, bool removeAnchors) override {}
    bool setAnchorDetection(std::set<VROAnchorDetection> types) override { return true; }
    void setCloudAnchorProvider(VROCloudAnchorProvider provider) override {}
    void setAutofocus(bool enabled) override {}
    bool isCameraAutoFocusEnabled() override { return false; }
    void setNumberOfTrackedImages(int numImages) override {}
    void loadARImageDatabase(std::shared_ptr<VROARImageDatabase> db) override {}
    void unloadARImageDatabase() override {}
    void addARImageTarget(std::shared_ptr<VROARImageTarget> target) override;
    void removeARImageTarget(std::shared_ptr<VROARImageTarget> target) override;

    /*
     Image targets from the passthrough camera. The headset's runtime tracks no
     images, so each frame the camera delivers (on its own thread) is searched
     for every target, and a found target becomes or moves its image anchor.
     y is the frame's luma plane; cameraPose is [qx, qy, qz, qw, px, py, pz] in
     the session's world with GL camera axes, intrinsics in frame pixels.
     Returns how many targets were found.
     */
    int processCameraFrame(const uint8_t *y, int width, int height, int stride,
                           const float cameraPose[7], float fx, float fy, float cx, float cy);
    bool hasImageTargets() const;
    void addARObjectTarget(std::shared_ptr<VROARObjectTarget> target) override {}
    void removeARObjectTarget(std::shared_ptr<VROARObjectTarget> target) override {}
    void hostCloudAnchor(std::shared_ptr<VROARAnchor> anchor, int ttlDays,
                         std::function<void(std::shared_ptr<VROARAnchor>)> onSuccess,
                         std::function<void(std::string error)> onFailure) override {
        if (onFailure) onFailure("Cloud anchors not supported on OpenXR");
    }
    void resolveCloudAnchor(std::string cloudAnchorId,
                            std::function<void(std::shared_ptr<VROARAnchor>)> onSuccess,
                            std::function<void(std::string error)> onFailure) override {
        if (onFailure) onFailure("Cloud anchors not supported on OpenXR");
    }
    std::shared_ptr<VROTexture> getCameraBackgroundTexture() override { return nullptr; }
    void setViewport(VROViewport viewport) override {}
    void setOrientation(VROCameraOrientation orientation) override {}
    void setWorldOrigin(VROMatrix4f relativeTransform) override {}
    void setVideoQuality(VROVideoQuality quality) override {}
    void setVisionModel(std::shared_ptr<VROVisionModel> visionModel) override {}

private:

    // ── OpenXR handles (not owned — owned by VROSceneRendererOpenXR) ───────────
    struct ImageTargetState;
    std::vector<std::shared_ptr<ImageTargetState>> _imageTargets;
    mutable std::mutex _imageTargetsMutex;
    std::function<bool(int64_t, float *)> _headLocator;
    std::mutex _headLocatorMutex;
    XrInstance _instance    = XR_NULL_HANDLE;
    XrSession  _session     = XR_NULL_HANDLE;
    XrSpace    _baseSpace    = XR_NULL_HANDLE;
    XrTime     _displayTime  = 0;
    VROVector3f _headPosition;

    // ── XR_EXT_plane_detection ─────────────────────────────────────────────────
    XrPlaneDetectorEXT _planeDetector = XR_NULL_HANDLE;
    PFN_xrCreatePlaneDetectorEXT     _pfnCreatePlaneDetector     = nullptr;
    PFN_xrDestroyPlaneDetectorEXT    _pfnDestroyPlaneDetector    = nullptr;
    PFN_xrBeginPlaneDetectionEXT     _pfnBeginPlaneDetection     = nullptr;
    PFN_xrGetPlaneDetectionStateEXT  _pfnGetPlaneDetectionState  = nullptr;
    PFN_xrGetPlaneDetectionsEXT      _pfnGetPlaneDetections      = nullptr;
    PFN_xrGetPlanePolygonBufferEXT   _pfnGetPlanePolygonBuffer   = nullptr;
    bool _detectionInFlight = false;
    std::chrono::steady_clock::time_point _lastSweepStart;

    // ── XR_FB_scene / XR_FB_spatial_entity(_query) ─────────────────────────────
    bool _sceneAvailable = false;
    PFN_xrQuerySpacesFB                       _pfnQuerySpaces             = nullptr;
    PFN_xrRetrieveSpaceQueryResultsFB         _pfnRetrieveSpaceQueryResults = nullptr;
    PFN_xrGetSpaceComponentStatusFB           _pfnGetSpaceComponentStatus = nullptr;
    PFN_xrSetSpaceComponentStatusFB           _pfnSetSpaceComponentStatus = nullptr;
    PFN_xrGetSpaceBoundingBox2DFB             _pfnGetSpaceBoundingBox2D   = nullptr;
    PFN_xrGetSpaceSemanticLabelsFB            _pfnGetSpaceSemanticLabels  = nullptr;
    PFN_xrGetSpaceBoundary2DFB                _pfnGetSpaceBoundary2D      = nullptr;
    bool                _sceneQueryInFlight = false;
    XrAsyncRequestIdFB  _sceneQueryRequestId = 0;
    std::chrono::steady_clock::time_point _lastSceneQuery;
    bool                _sceneDiagLogged = false;  // one-shot per-space diagnostics
    std::set<uint64_t>  _locatableRequested;       // spaces we've asked to enable LOCATABLE on

    // ── XR_FB_scene_capture (Space Setup on request) ───────────────────────────
    // One request at a time: the completion event carries the request id, and a
    // second Space Setup while one is open has nothing to add.
    PFN_xrRequestSceneCaptureFB _pfnRequestSceneCapture = nullptr;
    bool                 _sceneCapturePending   = false;
    XrAsyncRequestIdFB   _sceneCaptureRequestId = 0;
    SceneCaptureCallback _sceneCaptureCallback;  // strong: answered exactly once

    // ── XR_ANDROID_trackables ──────────────────────────────────────────────────
    XrTrackableTrackerANDROID _trackablePlaneTracker = XR_NULL_HANDLE;
    PFN_xrCreateTrackableTrackerANDROID  _pfnCreateTrackableTracker  = nullptr;
    PFN_xrDestroyTrackableTrackerANDROID _pfnDestroyTrackableTracker = nullptr;
    PFN_xrGetAllTrackablesANDROID        _pfnGetAllTrackables        = nullptr;
    PFN_xrGetTrackablePlaneANDROID       _pfnGetTrackablePlane       = nullptr;
    std::chrono::steady_clock::time_point _lastTrackableSweep;

    // planeId / space → Viro anchor, for tracking new / updated / removed planes.
    std::map<uint64_t, std::shared_ptr<VROARPlaneAnchor>> _planes;     // EXT path (planeId)
    std::map<uint64_t, std::shared_ptr<VROARPlaneAnchor>> _scenePlanes; // FB path (XrSpace handle)
    std::map<uint64_t, std::shared_ptr<VROARPlaneAnchor>> _trackablePlanes; // Android XR path (XrTrackableANDROID)
    bool   _relocatePending = false;
    XrTime _relocateAt      = 0;
    std::set<uint64_t> _relocateKeys;  // room planes not yet located since the base space moved

    std::unique_ptr<VROARFrame> _currentFrame;

    // ── Shared frame: XR_FB_spatial_entity + XR_META_spatial_entity_group_sharing
    //
    // Group sharing rather than XR_FB_spatial_entity_sharing on purpose: the FB
    // path shares to XrSpaceUserFB handles built from Meta account ids, which
    // only the Meta Platform SDK can supply and which this repo does not carry.
    // Group sharing keys off an app-chosen UUID instead, so the whole flow stays
    // inside OpenXR — and that UUID doubles as the co-location room key.
    bool _sharingAvailable = false;
    PFN_xrCreateSpatialAnchorFB _pfnCreateSpatialAnchor = nullptr;
    PFN_xrShareSpacesMETA       _pfnShareSpaces         = nullptr;

    using SharedFrameCallback =
        std::function<void(bool, std::string, std::string, std::string)>;

    // One shared-frame operation at a time. Two in flight would race on the
    // component-enable events, which carry no correlation back to the request
    // that asked for them — only the XrSpace they apply to.
    struct SharedFrameOp {
        enum class Phase { Idle, Creating, EnablingComponents, Sharing, Querying, Locating };
        Phase             phase = Phase::Idle;
        bool              joining = false;      // join vs create
        XrUuid            groupUuid{};
        XrSpace           space = XR_NULL_HANDLE;
        XrUuidEXT         spaceUuid{};
        XrAsyncRequestIdFB requestId = 0;
        int               pendingComponents = 0;
        SharedFrameCallback callback;
    };
    SharedFrameOp _sharedFrame;

    void finishSharedFrame(bool success, const std::string &error);
    bool enableSharedFrameComponent(XrSpace space, XrSpaceComponentTypeFB component);
    void locateAndReportSharedFrame();
    void beginGroupQuery();
    void processSharedFrameQueryResults(XrAsyncRequestIdFB requestId);

    // ── Android XR helpers ─────────────────────────────────────────────────────
    void collectTrackablePlanes();

    // ── EXT helpers ─────────────────────────────────────────────────────────
    void beginDetectionSweep();
    void collectDetectedPlanes();
    void populatePlaneAnchor(const std::shared_ptr<VROARPlaneAnchor> &anchor,
                             const XrPlaneDetectorLocationEXT &loc);
    std::vector<VROVector3f> queryPolygon(uint64_t planeId);

    // ── FB scene helpers ───────────────────────────────────────────────────────
    void beginSceneQuery();
    void processSceneQueryResults(XrAsyncRequestIdFB requestId);
    std::shared_ptr<VROARPlaneAnchor> buildPlaneFromSpace(XrSpace space);
    void relocateScenePlanes();
    void sortNearestFirst(std::vector<std::shared_ptr<VROARPlaneAnchor>> &anchors) const;
};

#endif  // ANDROID_VROARSESSIONOPENXR_H
