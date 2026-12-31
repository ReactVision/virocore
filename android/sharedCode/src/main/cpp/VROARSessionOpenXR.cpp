// VROARSessionOpenXR.cpp
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#include "VROARSessionOpenXR.h"

#include <android/log.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <set>

#include "VROARFrame.h"
#include "VROARNode.h"
#include "VROMatrix4f.h"
#include "VROQuaternion.h"
#include "VROVector3f.h"
#include "VROARImageAnchor.h"
#include "VROARImageTargetAndroid.h"
#include "VROImageAndroid.h"
#include "VROImageTrackerORB.h"
#include "VROPlatformUtil.h"

#undef LOG_TAG
#define LOG_TAG "VROARSessionOpenXR"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR,   LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN,    LOG_TAG, __VA_ARGS__)
#define ALOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, LOG_TAG, __VA_ARGS__)

// Re-run a detection sweep at most this often (ms). XR_EXT_plane_detection is
// asynchronous; re-arming every frame wastes power and produces no new data,
// so we throttle the begin/poll cycle.
static const int64_t kSweepThrottleMs = 500;

// Minimum plane area (m²) to report. Filters out tiny noisy patches.
static const float kMinPlaneArea = 0.04f;  // ≈ 20 cm × 20 cm

// Max planes to retrieve per sweep.
static const uint32_t kMaxPlanes = 64;

// ──────────────────────────────────────────────────────────────────────────────
// Conversion helpers
// ──────────────────────────────────────────────────────────────────────────────

// Local copy of the renderer's pose→matrix helper (static there, not exported).
static VROMatrix4f poseToMatrix(const XrPosef &pose) {
    VROQuaternion q(pose.orientation.x, pose.orientation.y,
                    pose.orientation.z, pose.orientation.w);
    VROMatrix4f m = q.getMatrix();
    m[12] = pose.position.x;
    m[13] = pose.position.y;
    m[14] = pose.position.z;
    return m;
}

// OpenXR's plane space has the plane in its local X-Y plane with the normal
// along +Z; Viro/ARKit/ARCore put the plane in the X-Z plane with the normal
// along +Y. Right-multiply the pose by this rotation (+90° about X) so the
// anchor's +Y axis points along the plane normal, matching the Viro convention
// used by ViroARPlane and the rest of the anchor pipeline.
static VROMatrix4f planeAxisCorrection() {
    VROQuaternion q = VROQuaternion::fromAngleAxis((float)M_PI_2, VROVector3f(1, 0, 0));
    return q.getMatrix();
}

static VROARPlaneAlignment mapAlignment(XrPlaneDetectorOrientationEXT o) {
    switch (o) {
        case XR_PLANE_DETECTOR_ORIENTATION_HORIZONTAL_UPWARD_EXT:
            return VROARPlaneAlignment::HorizontalUpward;
        case XR_PLANE_DETECTOR_ORIENTATION_HORIZONTAL_DOWNWARD_EXT:
            return VROARPlaneAlignment::HorizontalDownward;
        case XR_PLANE_DETECTOR_ORIENTATION_VERTICAL_EXT:
            return VROARPlaneAlignment::Vertical;
        case XR_PLANE_DETECTOR_ORIENTATION_ARBITRARY_EXT:
        default:
            return VROARPlaneAlignment::Horizontal;
    }
}

static VROARPlaneClassification mapClassification(XrPlaneDetectorSemanticTypeEXT s) {
    switch (s) {
        case XR_PLANE_DETECTOR_SEMANTIC_TYPE_FLOOR_EXT:    return VROARPlaneClassification::Floor;
        case XR_PLANE_DETECTOR_SEMANTIC_TYPE_CEILING_EXT:  return VROARPlaneClassification::Ceiling;
        case XR_PLANE_DETECTOR_SEMANTIC_TYPE_WALL_EXT:     return VROARPlaneClassification::Wall;
        case XR_PLANE_DETECTOR_SEMANTIC_TYPE_PLATFORM_EXT: return VROARPlaneClassification::Table;
        case XR_PLANE_DETECTOR_SEMANTIC_TYPE_UNDEFINED_EXT:
        default:                                           return VROARPlaneClassification::Unknown;
    }
}

// True if a plane's pose changed by 1 cm or about 1 degree. A plane here has its centre at its own
// origin, so VROARPlaneAnchor::hasSignificantChanges never sees it move: only the transform does.
static bool hasMoved(const VROARPlaneAnchor &anchor, const VROMatrix4f &transform) {
    const VROMatrix4f current = anchor.getTransform();
    if (current.extractTranslation().distance(transform.extractTranslation()) > 0.01f) {
        return true;
    }
    for (int axis = 0; axis < 3; ++axis) {
        const VROVector3f a(current[axis * 4], current[axis * 4 + 1], current[axis * 4 + 2]);
        const VROVector3f b(transform[axis * 4], transform[axis * 4 + 1], transform[axis * 4 + 2]);
        if (a.dot(b) < 0.99985f) {
            return true;
        }
    }
    return false;
}

static VROARPlaneAlignment mapAlignment(XrPlaneTypeANDROID type) {
    switch (type) {
        case XR_PLANE_TYPE_HORIZONTAL_UPWARD_FACING_ANDROID:
            return VROARPlaneAlignment::HorizontalUpward;
        case XR_PLANE_TYPE_HORIZONTAL_DOWNWARD_FACING_ANDROID:
            return VROARPlaneAlignment::HorizontalDownward;
        case XR_PLANE_TYPE_VERTICAL_ANDROID:
            return VROARPlaneAlignment::Vertical;
        case XR_PLANE_TYPE_ARBITRARY_ANDROID:
        default:
            return VROARPlaneAlignment::Horizontal;
    }
}

static VROARPlaneClassification mapClassification(XrPlaneLabelANDROID label) {
    switch (label) {
        case XR_PLANE_LABEL_WALL_ANDROID:    return VROARPlaneClassification::Wall;
        case XR_PLANE_LABEL_FLOOR_ANDROID:   return VROARPlaneClassification::Floor;
        case XR_PLANE_LABEL_CEILING_ANDROID: return VROARPlaneClassification::Ceiling;
        case XR_PLANE_LABEL_TABLE_ANDROID:   return VROARPlaneClassification::Table;
        case XR_PLANE_LABEL_UNKNOWN_ANDROID:
        default:                             return VROARPlaneClassification::Unknown;
    }
}

// Map a Meta scene semantic label (XR_FB_scene) to a Viro plane classification.
// Labels are strings like "FLOOR", "CEILING", "WALL_FACE", "TABLE", "COUCH", etc.
// A table is labelled "DESK" unless the app opts into Meta's DESK-to-TABLE
// migration, which this session does not.
static VROARPlaneClassification classifyLabel(const std::string &label) {
    if (label == "FLOOR")                                      return VROARPlaneClassification::Floor;
    if (label == "CEILING")                                    return VROARPlaneClassification::Ceiling;
    if (label == "WALL_FACE" || label == "INVISIBLE_WALL_FACE") return VROARPlaneClassification::Wall;
    if (label == "TABLE" || label == "DESK" || label == "STORAGE") return VROARPlaneClassification::Table;
    if (label == "COUCH" || label == "BED")                    return VROARPlaneClassification::Seat;
    if (label == "DOOR_FRAME")                                 return VROARPlaneClassification::Door;
    if (label == "WINDOW_FRAME")                               return VROARPlaneClassification::Window;
    return VROARPlaneClassification::Unknown;
}

// From the face's normal, not its label: a label names the object, and an
// OTHER or DESK face can point any way.
static VROARPlaneAlignment alignmentForTransform(const VROMatrix4f &transform) {
    // planeAxisCorrection() puts the normal on the plane's local +Y.
    float normalY = (transform.multiply(VROVector3f(0, 1, 0)) -
                     transform.extractTranslation()).y;
    if (normalY > 0.7f)  return VROARPlaneAlignment::HorizontalUpward;
    if (normalY < -0.7f) return VROARPlaneAlignment::HorizontalDownward;
    return VROARPlaneAlignment::Vertical;
}

// ──────────────────────────────────────────────────────────────────────────────
// Lifecycle
// ──────────────────────────────────────────────────────────────────────────────

VROARSessionOpenXR::VROARSessionOpenXR()
    : VROARSession(VROTrackingType::DOF6, VROWorldAlignment::Gravity) {
}

VROARSessionOpenXR::~VROARSessionOpenXR() {
    destroyPlaneDetector();
}

bool VROARSessionOpenXR::initPlaneDetection(XrInstance instance, XrSession session,
                                            XrSpace baseSpace) {
    _instance  = instance;
    _session   = session;
    _baseSpace = baseSpace;

    auto loadFn = [&](const char *name, void **fn) -> bool {
        XrResult r = xrGetInstanceProcAddr(_instance, name, (PFN_xrVoidFunction *)fn);
        if (XR_FAILED(r) || *fn == nullptr) {
            ALOGW("xrGetInstanceProcAddr('%s') failed: %d", name, (int)r);
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= loadFn("xrCreatePlaneDetectorEXT",    (void **)&_pfnCreatePlaneDetector);
    ok &= loadFn("xrDestroyPlaneDetectorEXT",   (void **)&_pfnDestroyPlaneDetector);
    ok &= loadFn("xrBeginPlaneDetectionEXT",    (void **)&_pfnBeginPlaneDetection);
    ok &= loadFn("xrGetPlaneDetectionStateEXT", (void **)&_pfnGetPlaneDetectionState);
    ok &= loadFn("xrGetPlaneDetectionsEXT",     (void **)&_pfnGetPlaneDetections);
    ok &= loadFn("xrGetPlanePolygonBufferEXT",  (void **)&_pfnGetPlanePolygonBuffer);

    if (!ok) {
        ALOGW("XR_EXT_plane_detection functions unavailable — plane detection disabled");
        return false;
    }

    XrPlaneDetectorCreateInfoEXT createInfo = { XR_TYPE_PLANE_DETECTOR_CREATE_INFO_EXT };
    createInfo.flags = XR_PLANE_DETECTOR_ENABLE_CONTOUR_BIT_EXT;  // request boundary polygons
    XrResult r = _pfnCreatePlaneDetector(_session, &createInfo, &_planeDetector);
    if (XR_FAILED(r)) {
        ALOGE("xrCreatePlaneDetectorEXT failed: %d", (int)r);
        _planeDetector = XR_NULL_HANDLE;
        return false;
    }

    ALOGV("XR_EXT_plane_detection initialised");
    return true;
}

bool VROARSessionOpenXR::initSceneDetection(XrInstance instance, XrSession session,
                                            XrSpace baseSpace) {
    _instance  = instance;
    _session   = session;
    _baseSpace = baseSpace;

    auto loadFn = [&](const char *name, void **fn) -> bool {
        XrResult r = xrGetInstanceProcAddr(_instance, name, (PFN_xrVoidFunction *)fn);
        if (XR_FAILED(r) || *fn == nullptr) {
            ALOGW("xrGetInstanceProcAddr('%s') failed: %d", name, (int)r);
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= loadFn("xrQuerySpacesFB",               (void **)&_pfnQuerySpaces);
    ok &= loadFn("xrRetrieveSpaceQueryResultsFB", (void **)&_pfnRetrieveSpaceQueryResults);
    ok &= loadFn("xrGetSpaceComponentStatusFB",   (void **)&_pfnGetSpaceComponentStatus);
    ok &= loadFn("xrSetSpaceComponentStatusFB",   (void **)&_pfnSetSpaceComponentStatus);
    ok &= loadFn("xrGetSpaceBoundingBox2DFB",     (void **)&_pfnGetSpaceBoundingBox2D);
    ok &= loadFn("xrGetSpaceSemanticLabelsFB",    (void **)&_pfnGetSpaceSemanticLabels);
    ok &= loadFn("xrGetSpaceBoundary2DFB",        (void **)&_pfnGetSpaceBoundary2D);

    if (!ok) {
        ALOGW("XR_FB_scene functions unavailable — scene plane source disabled");
        return false;
    }
    _sceneAvailable = true;
    ALOGV("XR_FB_scene initialised (room model from Space Setup)");

    // Shared coordinate frames (CL-H) ride on the same extension family. Loaded
    // best-effort and separately from `ok`: a runtime without group sharing must
    // still get the room model, which is the thing most Quest apps actually use.
    bool sharing = true;
    sharing &= loadFn("xrCreateSpatialAnchorFB", (void **)&_pfnCreateSpatialAnchor);
    sharing &= loadFn("xrShareSpacesMETA",       (void **)&_pfnShareSpaces);
    _sharingAvailable = sharing;
    ALOGV("shared coordinate frames: %s", sharing ? "available" : "unavailable");

    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// XR_FB_scene_capture — ask Horizon OS to run Space Setup
//
// As Meta's XrSceneModel sample does: an empty request (requestByteCount 0,
// request nullptr) from inside the running session, answered through
// xrPollEvent with XR_TYPE_EVENT_DATA_SCENE_CAPTURE_COMPLETE_FB. The sample
// reloads the room on a button afterwards; here the room query is re-armed as
// soon as the event arrives.
// ──────────────────────────────────────────────────────────────────────────────

bool VROARSessionOpenXR::initSceneCapture() {
    if (_instance == XR_NULL_HANDLE) return false;
    XrResult r = xrGetInstanceProcAddr(_instance, "xrRequestSceneCaptureFB",
                                       (PFN_xrVoidFunction *)&_pfnRequestSceneCapture);
    if (XR_FAILED(r) || _pfnRequestSceneCapture == nullptr) {
        ALOGW("xrGetInstanceProcAddr('xrRequestSceneCaptureFB') failed: %d — "
              "requestSpaceSetup unavailable", (int)r);
        _pfnRequestSceneCapture = nullptr;
        return false;
    }
    ALOGV("XR_FB_scene_capture initialised (Space Setup on request)");
    return true;
}

void VROARSessionOpenXR::requestSceneCapture(SceneCaptureCallback callback) {
    if (!callback) return;
    if (!supportsSceneCapture()) {
        ALOGW("[space-setup] request: unsupported (XR_FB_scene_capture not enabled, or no session)");
        callback(SceneCaptureStatus::Unsupported, 0);
        return;
    }
    if (_sceneCapturePending) {
        ALOGW("[space-setup] request: busy (request %llu still waiting)",
              (unsigned long long)_sceneCaptureRequestId);
        callback(SceneCaptureStatus::Busy, 0);
        return;
    }

    XrSceneCaptureRequestInfoFB info = { XR_TYPE_SCENE_CAPTURE_REQUEST_INFO_FB };
    info.next             = nullptr;
    info.requestByteCount = 0;
    info.request          = nullptr;

    XrAsyncRequestIdFB requestId = 0;
    XrResult r = _pfnRequestSceneCapture(_session, &info, &requestId);
    if (XR_FAILED(r)) {
        ALOGW("[space-setup] xrRequestSceneCaptureFB failed: %d", (int)r);
        callback(SceneCaptureStatus::Failed, (int)r);
        return;
    }
    ALOGV("[space-setup] requested (request %llu)", (unsigned long long)requestId);
    _sceneCaptureRequestId = requestId;
    _sceneCaptureCallback  = std::move(callback);
    _sceneCapturePending   = true;
}

void VROARSessionOpenXR::abandonSceneCapture(XrResult reason) {
    if (!_sceneCapturePending) return;
    ALOGW("[space-setup] request %llu abandoned: %d",
          (unsigned long long)_sceneCaptureRequestId, (int)reason);
    // Clear the state before answering, so the answer may ask again.
    SceneCaptureCallback callback = std::move(_sceneCaptureCallback);
    _sceneCaptureCallback  = nullptr;
    _sceneCapturePending   = false;
    _sceneCaptureRequestId = 0;
    if (callback) callback(SceneCaptureStatus::Failed, (int)reason);
}


bool VROARSessionOpenXR::initTrackablePlanes(XrInstance instance, XrSession session,
                                             XrSpace baseSpace) {
    _instance  = instance;
    _session   = session;
    _baseSpace = baseSpace;

    auto loadFn = [&](const char *name, void **fn) -> bool {
        XrResult r = xrGetInstanceProcAddr(_instance, name, (PFN_xrVoidFunction *)fn);
        if (XR_FAILED(r) || *fn == nullptr) {
            ALOGW("xrGetInstanceProcAddr('%s') failed: %d", name, (int)r);
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= loadFn("xrCreateTrackableTrackerANDROID",  (void **)&_pfnCreateTrackableTracker);
    ok &= loadFn("xrDestroyTrackableTrackerANDROID", (void **)&_pfnDestroyTrackableTracker);
    ok &= loadFn("xrGetAllTrackablesANDROID",        (void **)&_pfnGetAllTrackables);
    ok &= loadFn("xrGetTrackablePlaneANDROID",       (void **)&_pfnGetTrackablePlane);
    if (!ok) {
        ALOGW("XR_ANDROID_trackables functions unavailable — trackable planes disabled");
        return false;
    }

    XrTrackableTrackerCreateInfoANDROID createInfo = { XR_TYPE_TRACKABLE_TRACKER_CREATE_INFO_ANDROID };
    createInfo.trackableType = XR_TRACKABLE_TYPE_PLANE_ANDROID;
    XrResult r = _pfnCreateTrackableTracker(_session, &createInfo, &_trackablePlaneTracker);
    if (XR_FAILED(r)) {
        // XR_ERROR_PERMISSION_INSUFFICIENT until android.permission.SCENE_UNDERSTANDING_COARSE
        // is granted at runtime.
        ALOGE("xrCreateTrackableTrackerANDROID failed: %d", (int)r);
        _trackablePlaneTracker = XR_NULL_HANDLE;
        return false;
    }

    ALOGV("XR_ANDROID_trackables initialised (plane tracker)");
    return true;
}

void VROARSessionOpenXR::destroyPlaneDetector() {
    // The session is going: a Space Setup request still waiting will never hear
    // back, so it is answered now rather than left hanging.
    abandonSceneCapture(XR_ERROR_SESSION_LOST);
    _pfnRequestSceneCapture = nullptr;

    if (_planeDetector != XR_NULL_HANDLE && _pfnDestroyPlaneDetector) {
        _pfnDestroyPlaneDetector(_planeDetector);
    }
    if (_trackablePlaneTracker != XR_NULL_HANDLE && _pfnDestroyTrackableTracker) {
        _pfnDestroyTrackableTracker(_trackablePlaneTracker);
    }
    _planeDetector = XR_NULL_HANDLE;
    _trackablePlaneTracker = XR_NULL_HANDLE;
    _sceneAvailable = false;
    _planes.clear();
    _scenePlanes.clear();
    _trackablePlanes.clear();
}

// ──────────────────────────────────────────────────────────────────────────────
// Per-frame update — drives the async detection state machine
// ──────────────────────────────────────────────────────────────────────────────

std::unique_ptr<VROARFrame> &VROARSessionOpenXR::updateFrame() {
    if (_relocatePending && _displayTime >= _relocateAt) {
        _relocatePending = false;
        _lastTrackableSweep = std::chrono::steady_clock::time_point{};  // read them in the moved space now
        for (const auto &entry : _scenePlanes) {
            _relocateKeys.insert(entry.first);
        }
    }
    if (!_relocateKeys.empty()) {
        relocateScenePlanes();
    }

    // ── XR_FB_scene path: kick off / re-arm a room query on a slow cadence ────
    // The Meta room model is static within a session, but re-querying lets newly
    // completed Space Setup data appear. Throttle to once every ~5s while idle.
    if (_sceneAvailable && !_sceneQueryInFlight) {
        auto now = std::chrono::steady_clock::now();
        int64_t since = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - _lastSceneQuery).count();
        if (_lastSceneQuery.time_since_epoch().count() == 0 || since >= 5000) {
            beginSceneQuery();
        }
    }

    // ── XR_ANDROID_trackables path: planes the runtime tracks continuously ────
    if (_trackablePlaneTracker != XR_NULL_HANDLE) {
        auto now = std::chrono::steady_clock::now();
        int64_t since = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - _lastTrackableSweep).count();
        if (_lastTrackableSweep.time_since_epoch().count() == 0 || since >= kSweepThrottleMs) {
            _lastTrackableSweep = now;
            collectTrackablePlanes();
        }
    }

    // ── XR_EXT_plane_detection path (cross-vendor; absent on Meta runtime) ────
    if (_planeDetector == XR_NULL_HANDLE) {
        return _currentFrame;
    }

    if (!_detectionInFlight) {
        // Throttle re-arming so we don't spin the detector every frame.
        auto now = std::chrono::steady_clock::now();
        int64_t sinceLast = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - _lastSweepStart).count();
        if (_lastSweepStart.time_since_epoch().count() == 0 || sinceLast >= kSweepThrottleMs) {
            beginDetectionSweep();
        }
        return _currentFrame;
    }

    // A sweep is running — poll for completion.
    XrPlaneDetectionStateEXT state = XR_PLANE_DETECTION_STATE_NONE_EXT;
    XrResult r = _pfnGetPlaneDetectionState(_planeDetector, &state);
    if (XR_FAILED(r)) {
        ALOGW("xrGetPlaneDetectionStateEXT failed: %d", (int)r);
        _detectionInFlight = false;
        return _currentFrame;
    }

    switch (state) {
        case XR_PLANE_DETECTION_STATE_DONE_EXT:
            collectDetectedPlanes();
            _detectionInFlight = false;
            break;
        case XR_PLANE_DETECTION_STATE_ERROR_EXT:
        case XR_PLANE_DETECTION_STATE_FATAL_EXT:
            ALOGW("plane detection sweep failed (state=%d)", (int)state);
            _detectionInFlight = false;
            break;
        case XR_PLANE_DETECTION_STATE_PENDING_EXT:
        case XR_PLANE_DETECTION_STATE_NONE_EXT:
        default:
            break;  // still running — check again next frame
    }
    return _currentFrame;
}

void VROARSessionOpenXR::beginDetectionSweep() {
    static const XrPlaneDetectorOrientationEXT kOrientations[] = {
        XR_PLANE_DETECTOR_ORIENTATION_HORIZONTAL_UPWARD_EXT,
        XR_PLANE_DETECTOR_ORIENTATION_HORIZONTAL_DOWNWARD_EXT,
        XR_PLANE_DETECTOR_ORIENTATION_VERTICAL_EXT,
        XR_PLANE_DETECTOR_ORIENTATION_ARBITRARY_EXT,
    };
    static const XrPlaneDetectorSemanticTypeEXT kSemantics[] = {
        XR_PLANE_DETECTOR_SEMANTIC_TYPE_CEILING_EXT,
        XR_PLANE_DETECTOR_SEMANTIC_TYPE_FLOOR_EXT,
        XR_PLANE_DETECTOR_SEMANTIC_TYPE_WALL_EXT,
        XR_PLANE_DETECTOR_SEMANTIC_TYPE_PLATFORM_EXT,
    };

    XrPlaneDetectorBeginInfoEXT begin = { XR_TYPE_PLANE_DETECTOR_BEGIN_INFO_EXT };
    begin.baseSpace          = _baseSpace;
    begin.time               = _displayTime;
    begin.orientationCount   = (uint32_t)(sizeof(kOrientations) / sizeof(kOrientations[0]));
    begin.orientations       = kOrientations;
    begin.semanticTypeCount  = (uint32_t)(sizeof(kSemantics) / sizeof(kSemantics[0]));
    begin.semanticTypes      = kSemantics;
    begin.maxPlanes          = kMaxPlanes;
    begin.minArea            = kMinPlaneArea;
    // Search a generous volume centred on the world origin (eye-level start).
    begin.boundingBoxPose    = { {0, 0, 0, 1}, {0, 0, 0} };
    begin.boundingBoxExtent  = { 20.0f, 20.0f, 20.0f };

    XrResult r = _pfnBeginPlaneDetection(_planeDetector, &begin);
    if (XR_FAILED(r)) {
        ALOGW("xrBeginPlaneDetectionEXT failed: %d", (int)r);
        return;
    }
    _detectionInFlight = true;
    _lastSweepStart = std::chrono::steady_clock::now();
}

void VROARSessionOpenXR::collectDetectedPlanes() {
    XrPlaneDetectorGetInfoEXT info = { XR_TYPE_PLANE_DETECTOR_GET_INFO_EXT };
    info.baseSpace = _baseSpace;
    info.time      = _displayTime;

    // Two-call idiom: probe count, then fill.
    XrPlaneDetectorLocationsEXT locs = { XR_TYPE_PLANE_DETECTOR_LOCATIONS_EXT };
    locs.planeLocationCapacityInput = 0;
    XrResult r = _pfnGetPlaneDetections(_planeDetector, &info, &locs);
    if (XR_FAILED(r)) {
        ALOGW("xrGetPlaneDetectionsEXT (probe) failed: %d", (int)r);
        return;
    }

    uint32_t count = locs.planeLocationCountOutput;
    std::vector<XrPlaneDetectorLocationEXT> locations(
        count, { XR_TYPE_PLANE_DETECTOR_LOCATION_EXT });
    locs.planeLocationCapacityInput = count;
    locs.planeLocations             = locations.data();
    r = _pfnGetPlaneDetections(_planeDetector, &info, &locs);
    if (XR_FAILED(r)) {
        ALOGW("xrGetPlaneDetectionsEXT (fill) failed: %d", (int)r);
        return;
    }
    count = locs.planeLocationCountOutput;

    // Track which planeIds are present this sweep so we can remove stale ones.
    std::set<uint64_t> present;

    for (uint32_t i = 0; i < count; ++i) {
        const XrPlaneDetectorLocationEXT &loc = locations[i];
        bool tracked = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                       (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
        if (!tracked) {
            continue;
        }
        present.insert(loc.planeId);

        auto it = _planes.find(loc.planeId);
        if (it == _planes.end()) {
            // New plane.
            auto anchor = std::make_shared<VROARPlaneAnchor>();
            anchor->setId(std::to_string(loc.planeId));
            populatePlaneAnchor(anchor, loc);
            anchor->recordUpdate(true);
            _planes[loc.planeId] = anchor;
            addAnchor(anchor);  // fires anchorWasDetected
        } else {
            // Existing plane — update only on significant change (throttled).
            auto &anchor = it->second;
            VROVector3f newCenter(0, 0, 0);
            VROVector3f newExtent(loc.extents.width, 0, loc.extents.height);
            VROARPlaneAlignment newAlignment = mapAlignment(loc.orientation);
            std::vector<VROVector3f> newBoundary = queryPolygon(loc.planeId);

            const bool moved =
                    hasMoved(*anchor, poseToMatrix(loc.pose).multiply(planeAxisCorrection()));
            if (moved || (!anchor->shouldThrottleUpdate() &&
                anchor->hasSignificantChanges(newCenter, newExtent, newAlignment, newBoundary))) {
                populatePlaneAnchor(anchor, loc);
                anchor->recordUpdate(true);
                updateAnchor(anchor);  // fires anchorWillUpdate / anchorDidUpdate
            }
        }
    }

    // Remove planes that disappeared this sweep.
    for (auto it = _planes.begin(); it != _planes.end();) {
        if (present.find(it->first) == present.end()) {
            std::shared_ptr<VROARPlaneAnchor> gone = it->second;
            it = _planes.erase(it);
            removeAnchor(gone);  // fires anchorWasRemoved
        } else {
            ++it;
        }
    }
}

// Android XR reports a plane synchronously and per handle. An identity orientation
// already has +Y along the plane normal, so unlike the EXT path no axis correction
// is applied: width runs along X and height along Z.
void VROARSessionOpenXR::collectTrackablePlanes() {
    uint32_t count = 0;
    XrResult r = _pfnGetAllTrackables(_trackablePlaneTracker, 0, &count, nullptr);
    if (XR_FAILED(r)) {
        ALOGW("xrGetAllTrackablesANDROID (probe) failed: %d", (int)r);
        return;
    }
    std::vector<XrTrackableANDROID> trackables(count);
    r = _pfnGetAllTrackables(_trackablePlaneTracker, count, &count, trackables.data());
    if (XR_FAILED(r)) {
        ALOGW("xrGetAllTrackablesANDROID (fill) failed: %d", (int)r);
        return;
    }
    trackables.resize(std::min(count, kMaxPlanes));

    std::set<uint64_t> present;
    for (XrTrackableANDROID trackable : trackables) {
        XrTrackableGetInfoANDROID info = { XR_TYPE_TRACKABLE_GET_INFO_ANDROID };
        info.trackable = trackable;
        info.baseSpace = _baseSpace;
        info.time      = _displayTime;

        // Two-call idiom for the outline; vertexCountOutput is a pointer here.
        uint32_t vertexCount = 0;
        XrTrackablePlaneANDROID plane = { XR_TYPE_TRACKABLE_PLANE_ANDROID };
        plane.vertexCapacityInput = 0;
        plane.vertexCountOutput   = &vertexCount;
        r = _pfnGetTrackablePlane(_trackablePlaneTracker, &info, &plane);
        if (XR_FAILED(r)) {
            continue;
        }
        std::vector<XrVector2f> vertices(vertexCount);
        plane.vertexCapacityInput = vertexCount;
        plane.vertices            = vertices.data();
        r = _pfnGetTrackablePlane(_trackablePlaneTracker, &info, &plane);
        if (XR_FAILED(r)) {
            continue;
        }

        // A subsumed plane is a duplicate of the one that absorbed it.
        if (plane.trackingState != XR_TRACKING_STATE_TRACKING_ANDROID ||
            plane.subsumedByPlane != XR_NULL_TRACKABLE_ANDROID ||
            plane.extents.width * plane.extents.height < kMinPlaneArea) {
            continue;
        }
        present.insert((uint64_t)trackable);

        std::vector<VROVector3f> boundary;
        boundary.reserve(vertexCount);
        for (uint32_t i = 0; i < vertexCount && i < vertices.size(); ++i) {
            boundary.emplace_back(vertices[i].x, 0.0f, vertices[i].y);
        }

        const VROVector3f extent(plane.extents.width, 0, plane.extents.height);
        const VROARPlaneAlignment alignment = mapAlignment(plane.planeType);
        const VROMatrix4f transform = poseToMatrix(plane.centerPose);

        auto it = _trackablePlanes.find((uint64_t)trackable);
        const bool isNew = it == _trackablePlanes.end();
        std::shared_ptr<VROARPlaneAnchor> anchor;
        if (isNew) {
            anchor = std::make_shared<VROARPlaneAnchor>();
            anchor->setId(std::to_string((uint64_t)trackable));
        } else {
            anchor = it->second;
            if (!hasMoved(*anchor, transform) &&
                (anchor->shouldThrottleUpdate() ||
                 !anchor->hasSignificantChanges(VROVector3f(0, 0, 0), extent, alignment, boundary))) {
                continue;
            }
        }

        anchor->setTransform(transform);
        anchor->setCenter(VROVector3f(0, 0, 0));
        anchor->setExtent(extent);
        anchor->setAlignment(alignment);
        anchor->setClassification(mapClassification(plane.planeLabel));
        anchor->setBoundaryVertices(boundary);
        anchor->recordUpdate(true);

        if (isNew) {
            _trackablePlanes[(uint64_t)trackable] = anchor;
            addAnchor(anchor);
        } else {
            updateAnchor(anchor);
        }
    }

    for (auto it = _trackablePlanes.begin(); it != _trackablePlanes.end();) {
        if (present.find(it->first) == present.end()) {
            std::shared_ptr<VROARPlaneAnchor> gone = it->second;
            it = _trackablePlanes.erase(it);
            removeAnchor(gone);
        } else {
            ++it;
        }
    }
}

void VROARSessionOpenXR::populatePlaneAnchor(
        const std::shared_ptr<VROARPlaneAnchor> &anchor,
        const XrPlaneDetectorLocationEXT &loc) {
    // World transform, with the OpenXR→Viro plane-axis correction applied.
    VROMatrix4f transform = poseToMatrix(loc.pose).multiply(planeAxisCorrection());
    anchor->setTransform(transform);

    anchor->setCenter(VROVector3f(0, 0, 0));
    anchor->setExtent(VROVector3f(loc.extents.width, 0, loc.extents.height));
    anchor->setAlignment(mapAlignment(loc.orientation));
    anchor->setClassification(mapClassification(loc.semanticType));
    anchor->setBoundaryVertices(queryPolygon(loc.planeId));
}

std::vector<VROVector3f> VROARSessionOpenXR::queryPolygon(uint64_t planeId) {
    std::vector<VROVector3f> result;
    if (!_pfnGetPlanePolygonBuffer) {
        return result;
    }

    // Two-call idiom for the outer contour (polygon buffer index 0).
    XrPlaneDetectorPolygonBufferEXT poly = { XR_TYPE_PLANE_DETECTOR_POLYGON_BUFFER_EXT };
    poly.vertexCapacityInput = 0;
    XrResult r = _pfnGetPlanePolygonBuffer(_planeDetector, planeId, 0, &poly);
    if (XR_FAILED(r) || poly.vertexCountOutput == 0) {
        return result;
    }

    uint32_t n = poly.vertexCountOutput;
    std::vector<XrVector2f> verts(n);
    poly.vertexCapacityInput = n;
    poly.vertices            = verts.data();
    r = _pfnGetPlanePolygonBuffer(_planeDetector, planeId, 0, &poly);
    if (XR_FAILED(r)) {
        return result;
    }

    // Polygon vertices are 2D in the plane's local X-Y frame. Apply the same
    // +90°-about-X correction baked into the anchor transform so boundary
    // vertices are anchor-local (x, 0, z) as ViroARPlane expects.
    result.reserve(poly.vertexCountOutput);
    for (uint32_t i = 0; i < poly.vertexCountOutput; ++i) {
        result.emplace_back(verts[i].x, 0.0f, -verts[i].y);
    }
    return result;
}

// ──────────────────────────────────────────────────────────────────────────────
// Anchor lifecycle — mirrors VROARSessionARCore (delegate fan-out)
// ──────────────────────────────────────────────────────────────────────────────

void VROARSessionOpenXR::setDelegate(std::shared_ptr<VROARSessionDelegate> delegate) {
    VROARSession::setDelegate(delegate);
    // Each plane is published only once, to the scene attached when it is first
    // located, so a scene attached later is handed the planes found so far.
    if (delegate) {
        std::vector<std::shared_ptr<VROARPlaneAnchor>> known;
        for (const auto &entry : _planes) {
            known.push_back(entry.second);
        }
        for (const auto &entry : _scenePlanes) {
            known.push_back(entry.second);
        }
        for (const auto &entry : _trackablePlanes) {
            known.push_back(entry.second);
        }
        sortNearestFirst(known);
        ALOGV("handing %zu planes to the new scene", known.size());
        for (const auto &anchor : known) {
            delegate->anchorWasDetected(anchor);
        }
        // With none found yet, query now rather than at the next 5 s tick: right
        // after spatial data is granted the last query still found nothing, and
        // an app waiting for a plane may give up before the next one.
        if (_planes.empty() && _scenePlanes.empty() && _trackablePlanes.empty()) {
            _lastSceneQuery = std::chrono::steady_clock::time_point{};
        }
    }
}

// A ViroARPlane takes the first matching plane it is handed. A phone finds the
// planes in front of it first, but the room model arrives all at once in no
// useful order, so it is handed over nearest the wearer first.
void VROARSessionOpenXR::sortNearestFirst(
        std::vector<std::shared_ptr<VROARPlaneAnchor>> &anchors) const {
    std::stable_sort(anchors.begin(), anchors.end(),
                     [this](const std::shared_ptr<VROARPlaneAnchor> &a,
                            const std::shared_ptr<VROARPlaneAnchor> &b) {
                         return a->getTransform().extractTranslation().distance(_headPosition) <
                                b->getTransform().extractTranslation().distance(_headPosition);
                     });
}

void VROARSessionOpenXR::addAnchor(std::shared_ptr<VROARAnchor> anchor) {
    std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
    if (delegate) {
        delegate->anchorWasDetected(anchor);
    }
}

void VROARSessionOpenXR::removeAnchor(std::shared_ptr<VROARAnchor> anchor) {
    std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
    if (delegate) {
        delegate->anchorWasRemoved(anchor);
    }
}

void VROARSessionOpenXR::updateAnchor(std::shared_ptr<VROARAnchor> anchor) {
    std::shared_ptr<VROARSessionDelegate> delegate = getDelegate();
    if (delegate) {
        delegate->anchorWillUpdate(anchor);
    }
    anchor->updateNodeTransform();
    if (delegate) {
        delegate->anchorDidUpdate(anchor);
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Hit testing — software ray vs. the planes we already track
// ──────────────────────────────────────────────────────────────────────────────

std::vector<std::shared_ptr<VROARHitTestResult>>
VROARSessionOpenXR::performARHitTest(VROVector3f rayOrigin, VROVector3f rayDirection) const {
    std::vector<std::shared_ptr<VROARHitTestResult>> results;

    // rayIntersectPlane() requires a normalized direction, and normalizing also
    // makes the intersection distance come out in metres.
    static const float kMinRayLength = 1e-6f;
    if (rayDirection.magnitude() < kMinRayLength) {
        return results;
    }
    const VROVector3f dir = rayDirection.normalize();

    auto testPlane = [&](const std::shared_ptr<VROARPlaneAnchor> &plane) {
        if (!plane) {
            return;
        }
        const VROMatrix4f transform = plane->getTransform();
        const float *m = transform.getArray();

        // Plane-local +Y is the surface normal: populatePlaneAnchor() rotates the
        // OpenXR pose by planeAxisCorrection(), which lays the plane in local XZ.
        // The matrix is column-major, so m[4..6] is that Y basis vector.
        const VROVector3f normal       = VROVector3f(m[4], m[5], m[6]).normalize();
        const VROVector3f pointOnPlane = transform.extractTranslation();

        VROVector3f hit;
        if (!dir.rayIntersectPlane(pointOnPlane, normal, rayOrigin, &hit)) {
            return;  // exactly parallel to the surface, or the plane is behind us
        }

        // Bound the hit to the plane's extent, measured about its centre. The room
        // model reports a centre offset from the pose origin (see the bbox handling
        // in buildPlaneFromSpace), so testing about the origin would accept hits
        // hanging off the end of a desk or past the edge of a wall.
        const VROVector3f local  = transform.invert().multiply(hit);
        const VROVector3f centre = plane->getCenter();
        const VROVector3f extent = plane->getExtent();
        if (std::fabs(local.x - centre.x) > extent.x * 0.5f ||
            std::fabs(local.z - centre.z) > extent.z * 0.5f) {
            return;
        }

        // The world transform carries the plane's orientation with its position
        // replaced by the hit point. Callers place content with this, so dropping
        // the rotation would leave everything axis-aligned on a slanted surface.
        float world[16];
        memcpy(world, m, sizeof(world));
        world[12] = hit.x;
        world[13] = hit.y;
        world[14] = hit.z;

        // The local transform is that same point in the anchor's own space, which
        // is what VROARHitTestResult documents getLocalTransform() to return.
        const float localMtx[16] = { 1, 0, 0, 0,
                                     0, 1, 0, 0,
                                     0, 0, 1, 0,
                                     local.x, local.y, local.z, 1 };

        results.push_back(std::make_shared<VROARHitTestResult>(
                VROARHitTestResultType::ExistingPlaneUsingExtent,
                plane,
                (hit - rayOrigin).magnitude(),
                VROMatrix4f(world),
                VROMatrix4f(localMtx)));
    };

    // Both sources: initPlaneDetection() and initSceneDetection() are independent
    // and a runtime may expose either or both.
    for (const auto &entry : _planes) {
        testPlane(entry.second);
    }
    for (const auto &entry : _scenePlanes) {
        testPlane(entry.second);
    }
    for (const auto &entry : _trackablePlanes) {
        testPlane(entry.second);
    }

    std::sort(results.begin(), results.end(),
              [](const std::shared_ptr<VROARHitTestResult> &a,
                 const std::shared_ptr<VROARHitTestResult> &b) {
                  return a->getDistance() < b->getDistance();
              });
    return results;
}

// ──────────────────────────────────────────────────────────────────────────────
// XR_FB_scene — Meta room model (Space Setup) → plane anchors
// ──────────────────────────────────────────────────────────────────────────────

void VROARSessionOpenXR::beginSceneQuery() {
    if (!_pfnQuerySpaces) return;

    // Stamp the attempt time up-front so a failure still throttles the retry to
    // the normal cadence (otherwise a failing query re-fires every frame).
    _lastSceneQuery = std::chrono::steady_clock::now();

    // Load all spaces stored locally (the room entities from Space Setup). Use a
    // null filter — a storage-location filter would require XR_FB_spatial_entity
    // _storage (not enabled) and fails validation on this runtime.
    XrSpaceQueryInfoFB query = { XR_TYPE_SPACE_QUERY_INFO_FB };
    query.queryAction    = XR_SPACE_QUERY_ACTION_LOAD_FB;
    query.maxResultCount = 64;
    query.timeout        = 0;
    query.filter         = nullptr;
    query.excludeFilter  = nullptr;

    XrAsyncRequestIdFB requestId = 0;
    XrResult r = _pfnQuerySpaces(
        _session, reinterpret_cast<const XrSpaceQueryInfoBaseHeaderFB *>(&query), &requestId);
    if (XR_FAILED(r)) {
        ALOGW("xrQuerySpacesFB failed: %d", (int)r);
        return;
    }
    _sceneQueryRequestId = requestId;
    _sceneQueryInFlight  = true;
}

void VROARSessionOpenXR::onSpatialEvent(const XrEventDataBuffer &event) {
    switch (event.type) {
        case XR_TYPE_EVENT_DATA_SPACE_QUERY_RESULTS_AVAILABLE_FB: {
            auto *ev = reinterpret_cast<const XrEventDataSpaceQueryResultsAvailableFB *>(&event);
            // Both the room-model query and the shared-frame group query land
            // here; the request id is what tells them apart.
            if (_sharedFrame.phase == SharedFrameOp::Phase::Querying &&
                ev->requestId == _sharedFrame.requestId) {
                processSharedFrameQueryResults(ev->requestId);
            } else {
                processSceneQueryResults(ev->requestId);
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_SPACE_QUERY_COMPLETE_FB: {
            auto *ev = reinterpret_cast<const XrEventDataSpaceQueryCompleteFB *>(&event);
            if (_sharedFrame.phase == SharedFrameOp::Phase::Querying &&
                ev->requestId == _sharedFrame.requestId) {
                // Completing while still in Querying means the results event
                // never produced a space — nobody has shared to this group yet.
                finishSharedFrame(false, XR_FAILED(ev->result)
                    ? "group query failed: " + std::to_string((int)ev->result)
                    : "no shared frame published to this group yet");
                break;
            }
            if (XR_FAILED(ev->result)) {
                ALOGW("space query completed with error: %d", (int)ev->result);
            }
            _sceneQueryInFlight = false;
            break;
        }
        case XR_TYPE_EVENT_DATA_SPACE_SET_STATUS_COMPLETE_FB: {
            auto *ev = reinterpret_cast<const XrEventDataSpaceSetStatusCompleteFB *>(&event);

            // Shared-frame path owns this event while an operation is running on
            // the space it names; the scene path re-arms for everything else.
            if (_sharedFrame.phase == SharedFrameOp::Phase::EnablingComponents &&
                ev->space == _sharedFrame.space) {
                if (XR_FAILED(ev->result)) {
                    finishSharedFrame(false, "enabling anchor component failed: " +
                                              std::to_string((int)ev->result));
                    break;
                }
                if (--_sharedFrame.pendingComponents > 0) break;

                if (_sharedFrame.joining) {
                    locateAndReportSharedFrame();
                } else {
                    XrShareSpacesRecipientGroupsMETA recipients{
                        (XrStructureType)XR_TYPE_SHARE_SPACES_RECIPIENT_GROUPS_META };
                    recipients.groupCount = 1;
                    recipients.groups     = &_sharedFrame.groupUuid;

                    XrShareSpacesInfoMETA share{
                        (XrStructureType)XR_TYPE_SHARE_SPACES_INFO_META };
                    share.spaceCount    = 1;
                    share.spaces        = &_sharedFrame.space;
                    share.recipientInfo =
                        reinterpret_cast<const XrShareSpacesRecipientBaseHeaderMETA *>(&recipients);

                    XrAsyncRequestIdFB requestId = 0;
                    XrResult r = _pfnShareSpaces(_session, &share, &requestId);
                    if (XR_FAILED(r)) {
                        finishSharedFrame(false, "xrShareSpacesMETA failed: " +
                                                  std::to_string((int)r));
                        break;
                    }
                    _sharedFrame.requestId = requestId;
                    _sharedFrame.phase     = SharedFrameOp::Phase::Sharing;
                }
                break;
            }

            // A component (LOCATABLE) finished enabling — re-query promptly so the
            // now-locatable plane gets built without waiting the full cadence.
            if (!XR_FAILED(ev->result) && !_sceneQueryInFlight) {
                _lastSceneQuery = std::chrono::steady_clock::time_point{};  // re-arm next frame
            }
            break;
        }

        case XR_TYPE_EVENT_DATA_SPATIAL_ANCHOR_CREATE_COMPLETE_FB: {
            auto *ev = reinterpret_cast<const XrEventDataSpatialAnchorCreateCompleteFB *>(&event);
            if (_sharedFrame.phase != SharedFrameOp::Phase::Creating ||
                ev->requestId != _sharedFrame.requestId) break;

            if (XR_FAILED(ev->result)) {
                finishSharedFrame(false, "anchor creation failed: " +
                                          std::to_string((int)ev->result));
                break;
            }

            _sharedFrame.space     = ev->space;
            _sharedFrame.spaceUuid = ev->uuid;
            _sharedFrame.phase     = SharedFrameOp::Phase::EnablingComponents;

            // STORABLE before SHARABLE: an anchor that is not saved locally has
            // nothing to hand over. Each returns true only when it will actually
            // raise a completion event, so already-enabled does not hang the count.
            int pending = 0;
            if (enableSharedFrameComponent(ev->space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB)) pending++;
            if (enableSharedFrameComponent(ev->space, XR_SPACE_COMPONENT_TYPE_SHARABLE_FB)) pending++;
            _sharedFrame.pendingComponents = pending;

            // Nothing to wait for — both were already enabled.
            if (pending == 0) {
                _sharedFrame.pendingComponents = 1;
                XrEventDataSpaceSetStatusCompleteFB synthetic{
                    XR_TYPE_EVENT_DATA_SPACE_SET_STATUS_COMPLETE_FB };
                synthetic.result = XR_SUCCESS;
                synthetic.space  = ev->space;
                onSpatialEvent(*reinterpret_cast<const XrEventDataBuffer *>(&synthetic));
            }
            break;
        }

        case XR_TYPE_EVENT_DATA_SHARE_SPACES_COMPLETE_META: {
            auto *ev = reinterpret_cast<const XrEventDataShareSpacesCompleteMETA *>(&event);
            if (_sharedFrame.phase != SharedFrameOp::Phase::Sharing ||
                ev->requestId != _sharedFrame.requestId) break;

            if (XR_FAILED(ev->result)) {
                finishSharedFrame(false, "sharing the frame failed: " +
                                          std::to_string((int)ev->result));
                break;
            }
            locateAndReportSharedFrame();
            break;
        }

        case XR_TYPE_EVENT_DATA_SCENE_CAPTURE_COMPLETE_FB: {
            auto *ev = reinterpret_cast<const XrEventDataSceneCaptureCompleteFB *>(&event);
            if (!_sceneCapturePending || ev->requestId != _sceneCaptureRequestId) {
                ALOGW("[space-setup] completion for unknown request %llu (result %d) ignored",
                      (unsigned long long)ev->requestId, (int)ev->result);
                break;
            }
            ALOGV("[space-setup] request %llu complete: %d",
                  (unsigned long long)ev->requestId, (int)ev->result);

            // Query the room on the next frame rather than at the next 5 s tick,
            // so the planes Space Setup made reach onAnchorFound at once. A query
            // in flight finishes first; the zeroed stamp then fires the next one.
            // Re-armed on failure too: a cancelled Space Setup may still have
            // changed the room, and one extra query costs nothing.
            _lastSceneQuery = std::chrono::steady_clock::time_point{};

            SceneCaptureCallback callback = std::move(_sceneCaptureCallback);
            _sceneCaptureCallback  = nullptr;
            _sceneCapturePending   = false;
            _sceneCaptureRequestId = 0;
            if (callback) {
                callback(ev->result == XR_SUCCESS ? SceneCaptureStatus::Completed
                                                  : SceneCaptureStatus::Failed,
                         (int)ev->result);
            }
            break;
        }
        default:
            break;
    }
}

void VROARSessionOpenXR::processSceneQueryResults(XrAsyncRequestIdFB requestId) {
    if (!_pfnRetrieveSpaceQueryResults) return;

    // Two-call idiom: probe count, then fill.
    XrSpaceQueryResultsFB results = { XR_TYPE_SPACE_QUERY_RESULTS_FB };
    results.resultCapacityInput = 0;
    XrResult r = _pfnRetrieveSpaceQueryResults(_session, requestId, &results);
    if (XR_FAILED(r)) {
        ALOGW("xrRetrieveSpaceQueryResultsFB (probe) failed: %d", (int)r);
        return;
    }

    uint32_t count = results.resultCountOutput;
    std::vector<XrSpaceQueryResultFB> buf(count);
    results.resultCapacityInput = count;
    results.results             = buf.data();
    r = _pfnRetrieveSpaceQueryResults(_session, requestId, &results);
    if (XR_FAILED(r)) {
        ALOGW("xrRetrieveSpaceQueryResultsFB (fill) failed: %d", (int)r);
        return;
    }
    count = results.resultCountOutput;
    ALOGV("scene query returned %u spaces", count);

    // One-shot per-space diagnostics: dump component availability so we can see
    // why planes are / aren't being built on this device's room model.
    if (!_sceneDiagLogged && _pfnGetSpaceComponentStatus) {
        _sceneDiagLogged = true;
        auto compStr = [&](XrSpace s, XrSpaceComponentTypeFB t) -> const char * {
            XrSpaceComponentStatusFB st = { XR_TYPE_SPACE_COMPONENT_STATUS_FB };
            XrResult cr = _pfnGetSpaceComponentStatus(s, t, &st);
            if (XR_FAILED(cr)) return "err";
            return st.enabled ? "ON" : "off";
        };
        for (uint32_t i = 0; i < count; ++i) {
            XrSpace s = buf[i].space;
            ALOGV("space[%u]=%p  2D=%s 3D=%s LOCATABLE=%s SEMANTIC=%s ROOMLAYOUT=%s", i,
                  (void *)s,
                  compStr(s, XR_SPACE_COMPONENT_TYPE_BOUNDED_2D_FB),
                  compStr(s, XR_SPACE_COMPONENT_TYPE_BOUNDED_3D_FB),
                  compStr(s, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB),
                  compStr(s, XR_SPACE_COMPONENT_TYPE_SEMANTIC_LABELS_FB),
                  compStr(s, XR_SPACE_COMPONENT_TYPE_ROOM_LAYOUT_FB));
        }
    }

    std::set<uint64_t> present;
    std::vector<std::shared_ptr<VROARPlaneAnchor>> added;
    int built = 0, with2D = 0;
    for (uint32_t i = 0; i < count; ++i) {
        XrSpace space = buf[i].space;
        uint64_t key = (uint64_t)space;

        // Only spaces carrying a 2D boundary are planes (walls/floor/ceiling/desk).
        XrSpaceComponentStatusFB status = { XR_TYPE_SPACE_COMPONENT_STATUS_FB };
        if (!_pfnGetSpaceComponentStatus ||
            XR_FAILED(_pfnGetSpaceComponentStatus(space, XR_SPACE_COMPONENT_TYPE_BOUNDED_2D_FB, &status)) ||
            !status.enabled) {
            continue;
        }
        with2D++;

        // The plane needs LOCATABLE enabled before xrLocateSpace works. Room
        // entities load with LOCATABLE off, so enable it (async) the first time we
        // see the space; a later query cycle builds it once enabling completes.
        XrSpaceComponentStatusFB locStatus = { XR_TYPE_SPACE_COMPONENT_STATUS_FB };
        bool locatable = !XR_FAILED(_pfnGetSpaceComponentStatus(
                space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB, &locStatus)) && locStatus.enabled;
        if (!locatable) {
            if (_pfnSetSpaceComponentStatus &&
                _locatableRequested.find(key) == _locatableRequested.end()) {
                XrSpaceComponentStatusSetInfoFB setInfo = { XR_TYPE_SPACE_COMPONENT_STATUS_SET_INFO_FB };
                setInfo.componentType = XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB;
                setInfo.enabled       = XR_TRUE;
                setInfo.timeout       = 0;
                XrAsyncRequestIdFB rid = 0;
                if (XR_FAILED(_pfnSetSpaceComponentStatus(space, &setInfo, &rid))) {
                    ALOGW("enable LOCATABLE failed for space %p", (void *)space);
                } else {
                    _locatableRequested.insert(key);
                }
            }
            continue;  // build on a later cycle once LOCATABLE is enabled
        }

        present.insert(key);
        auto it = _scenePlanes.find(key);
        if (it != _scenePlanes.end()) {
            continue;  // already published; room model is static within a session
        }
        std::shared_ptr<VROARPlaneAnchor> anchor = buildPlaneFromSpace(space);
        if (anchor) {
            anchor->setId(std::to_string(key));
            anchor->recordUpdate(true);
            _scenePlanes[key] = anchor;
            added.push_back(anchor);
        }
    }
    sortNearestFirst(added);
    for (const auto &anchor : added) {
        addAnchor(anchor);  // fires anchorWasDetected → onAnchorFound
    }

    // Remove planes no longer present (e.g. room re-scanned).
    for (auto it = _scenePlanes.begin(); it != _scenePlanes.end();) {
        if (present.find(it->first) == present.end()) {
            std::shared_ptr<VROARPlaneAnchor> gone = it->second;
            it = _scenePlanes.erase(it);
            removeAnchor(gone);
        } else {
            ++it;
        }
    }
}

void VROARSessionOpenXR::onBaseSpaceChangePending(XrTime changeTime) {
    _relocatePending = true;
    _relocateAt      = changeTime;
}

void VROARSessionOpenXR::replaceBaseSpace(XrSpace baseSpace) {
    _baseSpace = baseSpace;
    _lastTrackableSweep = std::chrono::steady_clock::time_point{};
    for (const auto &entry : _scenePlanes) {
        _relocateKeys.insert(entry.first);
    }
}

// A plane that cannot be located this frame (tracking lost as the wearer
// recentred) is tried again on the next.
void VROARSessionOpenXR::relocateScenePlanes() {
    for (auto it = _relocateKeys.begin(); it != _relocateKeys.end();) {
        auto plane = _scenePlanes.find(*it);
        if (plane == _scenePlanes.end()) {
            it = _relocateKeys.erase(it);
            continue;
        }
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
        XrResult r = xrLocateSpace((XrSpace)plane->first, _baseSpace, _displayTime, &loc);
        if (XR_FAILED(r) ||
            !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ||
            !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            ++it;
            continue;
        }
        plane->second->setTransform(poseToMatrix(loc.pose).multiply(planeAxisCorrection()));
        plane->second->recordUpdate(true);
        updateAnchor(plane->second);
        it = _relocateKeys.erase(it);
    }
    if (_relocateKeys.empty()) {
        ALOGV("room planes located again after the base space moved");
    }
}

std::shared_ptr<VROARPlaneAnchor> VROARSessionOpenXR::buildPlaneFromSpace(XrSpace space) {
    // Locate the entity in the world frame.
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    XrResult r = xrLocateSpace(space, _baseSpace, _displayTime, &loc);
    bool located = !XR_FAILED(r) &&
                   (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                   (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    if (!located) {
        return nullptr;
    }

    // 2D bounding box (plane-local X-Y rect: offset = lower-left corner).
    XrRect2Df bbox = {};
    if (!_pfnGetSpaceBoundingBox2D ||
        XR_FAILED(_pfnGetSpaceBoundingBox2D(_session, space, &bbox))) {
        return nullptr;
    }

    // Semantic label (single label expected for a room-entity face).
    std::string label;
    if (_pfnGetSpaceSemanticLabels) {
        XrSemanticLabelsFB labels = { XR_TYPE_SEMANTIC_LABELS_FB };
        labels.bufferCapacityInput = 0;
        if (!XR_FAILED(_pfnGetSpaceSemanticLabels(_session, space, &labels)) &&
            labels.bufferCountOutput > 0) {
            std::vector<char> buf(labels.bufferCountOutput + 1, 0);
            labels.bufferCapacityInput = labels.bufferCountOutput;
            labels.buffer              = buf.data();
            if (!XR_FAILED(_pfnGetSpaceSemanticLabels(_session, space, &labels))) {
                label.assign(buf.data(), labels.bufferCountOutput);
                // Labels may be comma-separated; take the first.
                size_t comma = label.find(',');
                if (comma != std::string::npos) label = label.substr(0, comma);
            }
        }
    }

    auto anchor = std::make_shared<VROARPlaneAnchor>();

    // World transform with the OpenXR(+Z normal) → Viro(+Y normal) correction.
    VROMatrix4f transform = poseToMatrix(loc.pose).multiply(planeAxisCorrection());
    anchor->setTransform(transform);

    // Extent (width × height) and centre. The bbox offset is the lower-left
    // corner in plane-local X-Y; the plane centre sits at offset + extent/2.
    float w = bbox.extent.width, h = bbox.extent.height;
    float cx = bbox.offset.x + w * 0.5f;
    float cy = bbox.offset.y + h * 0.5f;
    anchor->setExtent(VROVector3f(w, 0, h));
    anchor->setCenter(VROVector3f(cx, 0, -cy));  // map plane-local (x,y) → (x,0,-y)
    anchor->setAlignment(alignmentForTransform(transform));
    anchor->setClassification(classifyLabel(label));

    // Boundary polygon (plane-local X-Y → anchor-local x,0,-y).
    if (_pfnGetSpaceBoundary2D) {
        XrBoundary2DFB boundary = { XR_TYPE_BOUNDARY_2D_FB };
        boundary.vertexCapacityInput = 0;
        if (!XR_FAILED(_pfnGetSpaceBoundary2D(_session, space, &boundary)) &&
            boundary.vertexCountOutput > 0) {
            std::vector<XrVector2f> verts(boundary.vertexCountOutput);
            boundary.vertexCapacityInput = boundary.vertexCountOutput;
            boundary.vertices            = verts.data();
            if (!XR_FAILED(_pfnGetSpaceBoundary2D(_session, space, &boundary))) {
                std::vector<VROVector3f> poly;
                poly.reserve(boundary.vertexCountOutput);
                for (uint32_t i = 0; i < boundary.vertexCountOutput; ++i) {
                    poly.emplace_back(verts[i].x, 0.0f, -verts[i].y);
                }
                anchor->setBoundaryVertices(poly);
            }
        }
    }

    ALOGV("scene plane: label='%s' %.2fx%.2f m", label.c_str(), w, h);
    return anchor;
}

// ──────────────────────────────────────────────────────────────────────────────
// Image targets from the passthrough camera
// ──────────────────────────────────────────────────────────────────────────────

struct VROARSessionOpenXR::ImageTargetState {
    std::shared_ptr<VROARImageTarget> target;
    std::unique_ptr<VROImageTrackerORB> tracker;
    std::shared_ptr<VROARImageAnchor> anchor;   // set on first detection
    std::string id;
};

void VROARSessionOpenXR::addARImageTarget(std::shared_ptr<VROARImageTarget> target) {
    std::shared_ptr<VROARImageTargetAndroid> androidTarget =
        std::dynamic_pointer_cast<VROARImageTargetAndroid>(target);
    std::shared_ptr<VROImageAndroid> image = androidTarget ?
        std::dynamic_pointer_cast<VROImageAndroid>(androidTarget->getImage()) : nullptr;
    if (!image) {
        ALOGW("Image target without a bitmap; targets from an image database are not tracked on a headset");
        return;
    }
    size_t length = 0, stride = 0;
    unsigned char *gray = image->getGrayscaleData(&length, &stride);
    if (!gray || length == 0) {
        ALOGW("Image target: could not read its pixels");
        return;
    }
    VROGrayImage gi;
    gi.data = gray;
    gi.width = image->getWidth();
    gi.height = image->getHeight();
    gi.stride = (int) stride;
    auto state = std::make_shared<ImageTargetState>();
    state->target = target;
    state->tracker.reset(new VROImageTrackerORB(gi, target->getPhysicalWidth()));
    state->id = androidTarget->getId().empty() ? std::to_string((unsigned long long) (uintptr_t) target.get())
                                               : androidTarget->getId();
    // gray belongs to the image (it keeps its grayscale copy); the tracker copied what it needs.
    if (!state->tracker->isTrackable()) {
        ALOGW("Image target %s has too little texture to be tracked", state->id.c_str());
    }
    target->initWithTrackingImpl(VROImageTrackingImpl::ARCore);
    std::lock_guard<std::mutex> lock(_imageTargetsMutex);
    _imageTargets.push_back(state);
}

void VROARSessionOpenXR::removeARImageTarget(std::shared_ptr<VROARImageTarget> target) {
    std::shared_ptr<VROARImageAnchor> anchor;
    {
        std::lock_guard<std::mutex> lock(_imageTargetsMutex);
        for (auto it = _imageTargets.begin(); it != _imageTargets.end(); ++it) {
            if ((*it)->target == target) {
                anchor = (*it)->anchor;
                _imageTargets.erase(it);
                break;
            }
        }
    }
    if (anchor) {
        removeAnchor(anchor);
    }
}

bool VROARSessionOpenXR::hasImageTargets() const {
    std::lock_guard<std::mutex> lock(_imageTargetsMutex);
    return !_imageTargets.empty();
}

int VROARSessionOpenXR::processCameraFrame(const uint8_t *y, int width, int height, int stride,
                                           const float cameraPose[7], float fx, float fy, float cx, float cy) {
    std::vector<std::shared_ptr<ImageTargetState>> targets;
    {
        std::lock_guard<std::mutex> lock(_imageTargetsMutex);
        targets = _imageTargets;
    }
    if (targets.empty() || !y) return 0;

    // Search a frame about 640 pixels wide: the camera's 1280 doubles the cost for no
    // gain at the distances a marker is read from.
    std::vector<uint8_t> half;
    VROGrayImage frame;
    if (width > 800) {
        int hw = width / 2, hh = height / 2;
        half.resize((size_t) hw * hh);
        for (int r = 0; r < hh; ++r) {
            const uint8_t *a = y + (size_t) (2 * r) * stride, *b = a + stride;
            for (int c = 0; c < hw; ++c) {
                half[(size_t) r * hw + c] = (uint8_t) ((a[2 * c] + a[2 * c + 1] + b[2 * c] + b[2 * c + 1] + 2) >> 2);
            }
        }
        frame.data = half.data(); frame.width = hw; frame.height = hh; frame.stride = hw;
        fx *= 0.5f; fy *= 0.5f; cx = (cx + 0.5f) * 0.5f - 0.5f; cy = (cy + 0.5f) * 0.5f - 0.5f;
    } else {
        frame.data = y; frame.width = width; frame.height = height; frame.stride = stride;
    }

    VROQuaternion q(cameraPose[0], cameraPose[1], cameraPose[2], cameraPose[3]);
    VROMatrix4f cameraToWorld = q.getMatrix();
    cameraToWorld[12] = cameraPose[4];
    cameraToWorld[13] = cameraPose[5];
    cameraToWorld[14] = cameraPose[6];

    int found = 0;
    for (const auto &state : targets) {
        VROImageTrackerResult r = state->tracker->find(frame, fx, fy, cx, cy);
        if (!r.found) continue;
        ++found;
        // Anchor axes in the camera's optical frame: X along the image's width, Y out of
        // the image towards the viewer, Z down the image (ARCore's augmented-image
        // convention, which the image markers expect). Then optical → GL camera axes
        // (Y and Z negated), then into the world.
        const auto &R = r.rotation;
        float ax[3] = {R[0], R[3], R[6]};
        float ay[3] = {-R[2], -R[5], -R[8]};
        float az[3] = {R[1], R[4], R[7]};
        VROMatrix4f local;
        local[0] = ax[0];  local[1] = -ax[1]; local[2] = -ax[2];  local[3] = 0;
        local[4] = ay[0];  local[5] = -ay[1]; local[6] = -ay[2];  local[7] = 0;
        local[8] = az[0];  local[9] = -az[1]; local[10] = -az[2]; local[11] = 0;
        local[12] = r.translation[0]; local[13] = -r.translation[1]; local[14] = -r.translation[2]; local[15] = 1;
        VROMatrix4f world = cameraToWorld.multiply(local);

        std::weak_ptr<VROARSessionOpenXR> self_w = shared_from_this();
        std::shared_ptr<ImageTargetState> st = state;
        VROPlatformDispatchAsyncRenderer([self_w, st, world] {
            std::shared_ptr<VROARSessionOpenXR> self = self_w.lock();
            if (!self) return;
            {
                std::lock_guard<std::mutex> lock(self->_imageTargetsMutex);
                if (std::find(self->_imageTargets.begin(), self->_imageTargets.end(), st) == self->_imageTargets.end()) {
                    return;   // removed meanwhile
                }
            }
            bool isNew = !st->anchor;
            if (isNew) {
                st->anchor = std::make_shared<VROARImageAnchor>(st->target, VROARImageTrackingMethod::Tracking);
                st->anchor->setId(st->id);
                st->target->setAnchor(st->anchor);
            }
            st->anchor->setTransform(world);
            if (isNew) {
                self->addAnchor(st->anchor);
            } else {
                self->updateAnchor(st->anchor);
            }
        });
    }
    return found;
}
