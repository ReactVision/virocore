// VROSceneRendererOpenXR.cpp
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#include "VROSceneRendererOpenXR.h"
#include "VROOpenXRRiveFrameListener.h"
#include "VROOpenXRRivePanelFallback.h"
#include "VROOpenXRRivePanelProducer.h"
#include "VROPanelCoverage.h"

#include <android/log.h>
#include <algorithm>
#include <cstring>
#include <sys/prctl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "VRORendererConfiguration.h"
#include "VRODriverOpenGLAndroidOpenXR.h"
#include "VRODisplayOpenGLOpenXR.h"
#include "VROInputControllerOpenXR.h"
#include "VROARSessionOpenXR.h"
#include "VRONode.h"
#include "VRONodeCamera.h"
#include "VRORenderContext.h"
#include "VROARScene.h"
#include "VROSceneController.h"
#include "VROLog.h"
#include "VROAllocationTracker.h"
#include "VROTime.h"
#include "VROThreadRestricted.h"
#include "VROPlatformUtil.h"

#define LOG_TAG "VRORendererOpenXR"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR,   LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN,    LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO,    LOG_TAG, __VA_ARGS__)
#define ALOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, LOG_TAG, __VA_ARGS__)

// ──────────────────────────────────────────────────────────────────────────────
// Required extensions
// ──────────────────────────────────────────────────────────────────────────────

// Hard requirements: every conformant OpenXR runtime exposes these. If one is
// missing we genuinely cannot run, on any device.
static const char *const kHardRequiredExtensions[] = {
    XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,   // GLES context binding (mandatory)
};
static constexpr uint32_t kHardRequiredExtensionCount =
    sizeof(kHardRequiredExtensions) / sizeof(kHardRequiredExtensions[0]);

// Soft requirements: required on Meta's runtime, but enabled iff the active
// runtime actually enumerates them. PICO OS 6 advertises android_create_instance
// but is stricter than Meta about the chained XrInstanceCreateInfoAndroidKHR;
// we only chain that struct when the extension is genuinely enabled.
static const char *const kSoftRequiredExtensions[] = {
    XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
};
static constexpr uint32_t kSoftRequiredExtensionCount =
    sizeof(kSoftRequiredExtensions) / sizeof(kSoftRequiredExtensions[0]);

static constexpr const char *const kOptionalExtensions[] = {
    XR_FB_PASSTHROUGH_EXTENSION_NAME,           // mixed reality (Quest 2 BW, Quest 3 color)
    XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME,  // 90 / 120 Hz mode
    XR_EXT_HAND_TRACKING_EXTENSION_NAME,        // M3: skeletal hand tracking (26 joints)
    "XR_LOGITECH_mx_ink_stylus_interaction",     // Logitech MX Ink pressure + spatial poses
    XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME,     // M3: aim pose + pinch strength from runtime
    XR_EXT_PLANE_DETECTION_EXTENSION_NAME,      // M5: real-time plane detection (cross-vendor)
    XR_FB_SCENE_EXTENSION_NAME,                 // M5: Meta room model (Space Setup) — bbox/boundary/labels
    XR_FB_SPATIAL_ENTITY_EXTENSION_NAME,        // M5: spatial entity components
    XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME,  // M5: query stored room entities
    XR_FB_SCENE_CAPTURE_EXTENSION_NAME,         // requestSpaceSetup(): ask Horizon OS to run Space Setup
    XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, // eye-gaze ray as an onHover source (Quest Pro only)
    XR_FB_FOVEATION_EXTENSION_NAME,                   // foveated rendering (fill-rate win on high-PPD)
    XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME,     // foveation level / area / dynamic config
    XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME,      // apply foveation profile to live swapchain
    "XR_META_foveation_eye_tracked",                  // gaze-driven foveation (perm-gated; flagged only)
    XR_FB_SPACE_WARP_EXTENSION_NAME,                  // ASW motion-vector reprojection (flagged; loop TODO)
    XR_EXT_LOCAL_FLOOR_EXTENSION_NAME,                // floor-level reference space (PICO 4 Ultra; OpenXR 1.1 core)
    XR_META_BOUNDARY_VISIBILITY_EXTENSION_NAME, // hide the boundary while passthrough shows the room
    XR_FB_RENDER_MODEL_EXTENSION_NAME,          // real controller GLBs from the runtime (Quest Touch / Touch Plus / Touch Pro)
    XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME, // optional native curved panels
    XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME,    // skinned hand mesh for hand occlusion (capsules without it)
    XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME, // head pose at a passthrough camera frame's timestamp (recording)

    // CL-H: co-location. All three are needed and none of them is optional to
    // each other — an anchor has to be STORABLE before it can be SHARABLE, and
    // sharing to a group needs the META extension on top of the FB pair.
    //
    // Requesting them here is not a formality. xrGetInstanceProcAddr refuses a
    // function whose extension was not enabled at instance creation, so without
    // these three lines `loadFn("xrShareSpacesMETA", …)` fails, _sharingAvailable
    // stays false, and every shared-frame call answers "XR_META_spatial_entity_
    // group_sharing not present" on a headset that supports it perfectly well.
    XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME,      // CL-H: persist the anchor (STORABLE)
    XR_FB_SPATIAL_ENTITY_SHARING_EXTENSION_NAME,      // CL-H: mark it shareable (SHARABLE)
    XR_META_SPATIAL_ENTITY_SHARING_EXTENSION_NAME,       // CL-H: declares xrShareSpacesMETA itself
    XR_META_SPATIAL_ENTITY_GROUP_SHARING_EXTENSION_NAME, // CL-H: the group-uuid recipient and filter
    "XR_EXT_hand_interaction",                        // Android XR pinch/poke/aim/grasp input (glasses & hand-first headsets)
};
static constexpr size_t kOptionalExtensionCount =
    sizeof(kOptionalExtensions) / sizeof(kOptionalExtensions[0]);

// Checked here rather than trusted, because the failure has no symptom on this
// side of the bridge. An extension missing from the list above is not a compile
// error and not a runtime warning: xrGetInstanceProcAddr simply refuses the
// function, the capability flag stays false, and the feature reports itself
// unsupported on hardware that supports it. Co-location shipped that way once —
// every layer beneath was finished and three names were absent from this array.
//
// Recursive rather than looping: this has to be a constant expression under
// -std=c++14, which is what the Android build uses.
constexpr bool xrSameName(const char *a, const char *b) {
    return *a == *b && (*a == '\0' || xrSameName(a + 1, b + 1));
}
constexpr bool xrListHas(const char *const *list, size_t n, const char *needle) {
    return n != 0 && (xrSameName(list[n - 1], needle) || xrListHas(list, n - 1, needle));
}

static_assert(xrListHas(kOptionalExtensions, kOptionalExtensionCount,
                        XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME),
              "co-location: an anchor must be STORABLE before it can be shared");
static_assert(xrListHas(kOptionalExtensions, kOptionalExtensionCount,
                        XR_FB_SPATIAL_ENTITY_SHARING_EXTENSION_NAME),
              "co-location: the SHARABLE component needs XR_FB_spatial_entity_sharing");
static_assert(xrListHas(kOptionalExtensions, kOptionalExtensionCount,
                        XR_META_SPATIAL_ENTITY_SHARING_EXTENSION_NAME),
              "co-location: xrShareSpacesMETA is declared by XR_META_spatial_entity_sharing, not "
              "by the group-sharing extension \u2014 enabling only the latter loads no function");
static_assert(xrListHas(kOptionalExtensions, kOptionalExtensionCount,
                        XR_META_SPATIAL_ENTITY_GROUP_SHARING_EXTENSION_NAME),
              "co-location: xrShareSpacesMETA is unreachable unless this is enabled at "
              "instance creation — see VROARSessionOpenXRSharedFrame.cpp");
static_assert(xrListHas(kOptionalExtensions, kOptionalExtensionCount,
                        XR_FB_SCENE_CAPTURE_EXTENSION_NAME),
              "requestSpaceSetup: xrRequestSceneCaptureFB is refused unless "
              "XR_FB_scene_capture is enabled at instance creation");

// PICO (ByteDance) controller-interaction extensions. These gate the
// /interaction_profiles/bytedance/* binding paths used in VROInputControllerOpenXR;
// absent on Meta runtimes (skipped), present on PICO (enabled so the input
// layer's PICO profile suggestions resolve). String literals avoid a header
// dependency that may predate these vendor extensions.
static const char *const kPicoControllerExtensions[] = {
    "XR_BD_controller_interaction",        // Neo3 / 4 / 4 Pro / G3 profiles
    "XR_BD_ultra_controller_interaction",  // PICO 4 Ultra (pico4s) profile
};
static constexpr uint32_t kPicoControllerExtensionCount =
    sizeof(kPicoControllerExtensions) / sizeof(kPicoControllerExtensions[0]);

// ──────────────────────────────────────────────────────────────────────────────
// Utility macros
// ──────────────────────────────────────────────────────────────────────────────

#define XR_CHECK(call)                                                           \
    do {                                                                         \
        XrResult _r = (call);                                                    \
        if (XR_FAILED(_r)) {                                                     \
            ALOGE("OpenXR call failed at %s:%d  result=%d  expr: %s",           \
                  __FILE__, __LINE__, (int)_r, #call);                           \
        }                                                                        \
    } while (0)

#define XR_RETURN_FALSE(call)                                                    \
    do {                                                                         \
        XrResult _r = (call);                                                    \
        if (XR_FAILED(_r)) {                                                     \
            ALOGE("OpenXR fatal at %s:%d  result=%d  expr: %s",                 \
                  __FILE__, __LINE__, (int)_r, #call);                           \
            return false;                                                        \
        }                                                                        \
    } while (0)

// Eye swapchains alive across every renderer in the process, logged when a
// session creates or destroys them (never per frame). Two per live session;
// more after a reload or background cycle means a session leaked its pair.
static std::atomic<int> sLiveEyeSwapchains{0};

// ──────────────────────────────────────────────────────────────────────────────
// Conversion helpers
// ──────────────────────────────────────────────────────────────────────────────

static VROVector3f xrVec3ToVRO(XrVector3f v) {
    return VROVector3f(v.x, v.y, v.z);
}

static VROMatrix4f xrPoseToMatrix(const XrPosef &pose) {
    VROQuaternion q(pose.orientation.x, pose.orientation.y,
                    pose.orientation.z, pose.orientation.w);
    VROMatrix4f rot = q.getMatrix();
    rot[12] = pose.position.x;
    rot[13] = pose.position.y;
    rot[14] = pose.position.z;
    return rot;
}

// Compute a projection matrix from OpenXR FoV angles (tangent half-angles).
static VROMatrix4f xrFovToProjection(const XrFovf &fov,
                                      float nearZ = 0.1f,
                                      float farZ  = 1000.0f) {
    const float left   = tanf(fov.angleLeft);
    const float right  = tanf(fov.angleRight);
    const float down   = tanf(fov.angleDown);
    const float up     = tanf(fov.angleUp);

    const float w  =  right - left;
    const float h  =  up    - down;
    const float q  = -(farZ + nearZ) / (farZ - nearZ);
    const float qn = -2.0f * farZ * nearZ / (farZ - nearZ);

    float m[16] = {};
    m[0]  =  2.0f / w;
    m[5]  =  2.0f / h;
    m[8]  =  (right + left) / w;
    m[9]  =  (up    + down) / h;
    m[10] =  q;
    m[11] = -1.0f;
    m[14] =  qn;
    return VROMatrix4f(m);
}

// ──────────────────────────────────────────────────────────────────────────────
// Constructor / Destructor
// ──────────────────────────────────────────────────────────────────────────────

VROSceneRendererOpenXR::VROSceneRendererOpenXR(VRORendererConfiguration config,
                                               std::shared_ptr<gvr::AudioApi> gvrAudio,
                                               jobject view, jobject activity, JNIEnv *env,
                                               VROOpenXRRenderQuality renderQuality)
    : _gvrAudio(gvrAudio),
      _renderQuality(renderQuality)
{
    // Hold global refs so these objects live as long as the renderer
    _activity = env->NewGlobalRef(activity);
    _jview    = env->NewGlobalRef(view);
    env->GetJavaVM(&_jvm);
    _handUpdate = std::make_shared<VROHandUpdateOpenXR>(_jview);

    if (!initOpenXR()) {
        ALOGE("initOpenXR() failed — Quest renderer will not function");
        return;
    }
    if (!createEGLContext()) {
        ALOGE("createEGLContext() failed");
        return;
    }
    if (!createSession()) {
        ALOGE("createSession() failed");
        return;
    }

    // Create the OpenXR driver and assign it to both the derived-class field
    // (for getOpenXRDisplay()) and the base-class _driver (for setSceneController etc.)
    _openxrDriver = std::make_shared<VRODriverOpenGLAndroidOpenXR>(gvrAudio);
    _driver = _openxrDriver;  // base class std::shared_ptr<VRODriverOpenGLAndroid>
    _inputController = std::make_shared<VROInputControllerOpenXR>(_openxrDriver);
    _inputController->setLogitechStylusAvailable(_logitechStylusAvailable);
    _inputController->createActionSet(_instance, _session, _eyeGazeSupported,
                                      _handInteractionAvailable,
                                      _bdControllerAvailable,
                                      _bdUltraControllerAvailable);
    initHandTracking();  // no-op if XR_EXT_hand_tracking not available on this device
    if (_renderModelAvailable) {
        // Real controller models from the runtime; without this every hand
        // falls back to the bundled / PICO system GLB.
        _inputController->initRenderModels(_instance, _session);
    }

    // Wire the B and Y buttons to Android's back-press so React Native's
    // BackHandler fires in VRActivity. The callback runs on the render thread;
    // ViroViewOpenXR.onNativeBackButton() posts to the UI thread internally.
    {
        JavaVM *jvm = _jvm;
        jobject jview = _jview;  // global ref — safe to capture
        _inputController->setBackButtonCallback([jvm, jview]() {
            JNIEnv *env = nullptr;
            bool attached = false;
            if (jvm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
                jvm->AttachCurrentThread(&env, nullptr);
                attached = true;
            }
            if (env) {
                jclass cls = env->GetObjectClass(jview);
                jmethodID mid = env->GetMethodID(cls, "onNativeBackButton", "()V");
                env->DeleteLocalRef(cls);
                if (mid) env->CallVoidMethod(jview, mid);
            }
            if (attached) jvm->DetachCurrentThread();
        });
    }

    // Create the shared VRORenderer and wire it to the input controller.
    // VROSceneRenderer::_renderer is null until explicitly set here — every other
    // platform (GVR, OVR) does the equivalent in their constructor.
    _renderer = std::make_shared<VRORenderer>(config, _inputController);

    // Hand occlusion shares the input controller's hand trackers (null when
    // hand tracking is unavailable, in which case it never draws). The base
    // render pass calls the prepass per eye, right after clearing its target —
    // the HDR target on Quest, not the swapchain, so it cannot live here in
    // renderEye().
    _handOcclusion = std::make_shared<VROHandOcclusionOpenXR>();
    _handOcclusion->init(_instance, _handMeshAvailable,
                         _inputController->getLocateHandJointsFn(),
                         _inputController->getHandTracker(0),
                         _inputController->getHandTracker(1));
    // The joints listener reads through the same trackers.
    _handJoints.init(_inputController->getLocateHandJointsFn(),
                     _inputController->getHandTracker(0),
                     _inputController->getHandTracker(1));
    {
        std::weak_ptr<VROHandOcclusionOpenXR> handOcclusion_w = _handOcclusion;
        _renderer->getRenderContext()->setDepthPrepass(
            [handOcclusion_w](const VRORenderContext &context, std::shared_ptr<VRODriver> &driver) {
                std::shared_ptr<VROHandOcclusionOpenXR> handOcclusion = handOcclusion_w.lock();
                if (handOcclusion) {
                    handOcclusion->renderDepth(
                        context.getProjectionMatrix().multiply(context.getViewMatrix()), driver);
                }
            });
        _renderer->getRenderContext()->setOverlayPass(
            [handOcclusion_w](const VRORenderContext &context, std::shared_ptr<VRODriver> &driver) {
                std::shared_ptr<VROHandOcclusionOpenXR> handOcclusion = handOcclusion_w.lock();
                if (handOcclusion) {
                    handOcclusion->renderOutline(
                        context.getProjectionMatrix().multiply(context.getViewMatrix()),
                        context.getViewMatrix().invert().extractTranslation(), driver);
                }
            });
    }


    // Give the renderer a point of view so the culling camera tracks the head.
    // With none, VRORenderer::updateCamera falls back to position (0,0,0) — the
    // app-space origin. That was survivable while the origin sat at head height,
    // but under a LOCAL_FLOOR origin it parks the camera on the physical floor:
    // the view frustum's apex drops ~1.6 m, culling anything held near the hands
    // (controller mesh, pointer beam), and every shader reading camera_position
    // (VROPolyline's billboarding, specular) bills toward the floor. The per-eye
    // view matrices in renderEye() already use the full pose, so this only
    // corrects culling, hit-testing and shader inputs — not the rendered viewpoint.
    // An identity VRONodeCamera keeps baseRotation identity, so head rotation
    // still drives orientation exactly as before.
    _pointOfView = std::make_shared<VRONode>();
    _pointOfView->setCamera(std::make_shared<VRONodeCamera>());
    _renderer->setPointOfView(_pointOfView);

    // OpenXR owns its own render thread — bypass the GLSurfaceView dispatcher.
    // VROPlatformDrainRendererQueue() is called at the top of each renderFrame().
    VROPlatformSetUseDirectRendererQueue(true);

    // Release the EGL context from the main thread so the render thread can
    // take exclusive ownership via eglMakeCurrent in renderLoop().
    // EGL contexts can only be current on one thread at a time.
    eglMakeCurrent(_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    ALOGV("VROSceneRendererOpenXR constructed successfully");
}

VROSceneRendererOpenXR::~VROSceneRendererOpenXR() {
    onDestroy();
}

// ──────────────────────────────────────────────────────────────────────────────
// OpenXR initialisation
// ──────────────────────────────────────────────────────────────────────────────

bool VROSceneRendererOpenXR::initOpenXR() {
    // ── Initialize loader (MUST be first OpenXR call on Android) ─────────────
    // Without this the loader cannot locate the Meta Quest runtime and
    // xrEnumerateInstanceExtensionProperties returns 0 extensions.
    {
        PFN_xrInitializeLoaderKHR pfnInitLoader = nullptr;
        xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                              (PFN_xrVoidFunction *)&pfnInitLoader);
        if (!pfnInitLoader) {
            ALOGE("xrInitializeLoaderKHR not available — OpenXR loader too old?");
            return false;
        }
        XrLoaderInitInfoAndroidKHR loaderInfo = {
            XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR
        };
        loaderInfo.applicationVM      = _jvm;
        loaderInfo.applicationContext = _activity;
        XrResult loaderResult = pfnInitLoader(
            (const XrLoaderInitInfoBaseHeaderKHR *)&loaderInfo);
        if (XR_FAILED(loaderResult)) {
            ALOGE("xrInitializeLoaderKHR failed: %d", (int)loaderResult);
            return false;
        }
        ALOGV("xrInitializeLoaderKHR OK");
    }

    // ── Enumerate available extensions ────────────────────────────────────────
    uint32_t extCount = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> availableExts(extCount,
        { XR_TYPE_EXTENSION_PROPERTIES });
    xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount,
                                            availableExts.data());

    // Verify HARD-required extensions are present. Missing => unrunnable.
    for (uint32_t i = 0; i < kHardRequiredExtensionCount; ++i) {
        bool found = false;
        for (auto &ext : availableExts) {
            if (strcmp(ext.extensionName, kHardRequiredExtensions[i]) == 0) {
                found = true; break;
            }
        }
        if (!found) {
            ALOGE("Required OpenXR extension not available: %s",
                  kHardRequiredExtensions[i]);
            return false;
        }
    }

    // Build the extension list: hard-required + soft-required-if-present + optionals-if-present.
    std::vector<const char *> enabledExts(kHardRequiredExtensions,
                                           kHardRequiredExtensions + kHardRequiredExtensionCount);
    bool androidCreateInstanceEnabled = false;
    for (uint32_t i = 0; i < kSoftRequiredExtensionCount; ++i) {
        for (auto &ext : availableExts) {
            if (strcmp(ext.extensionName, kSoftRequiredExtensions[i]) == 0) {
                enabledExts.push_back(kSoftRequiredExtensions[i]);
                if (strcmp(kSoftRequiredExtensions[i],
                           XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME) == 0) {
                    androidCreateInstanceEnabled = true;
                }
                ALOGV("Soft-required extension enabled: %s", kSoftRequiredExtensions[i]);
                break;
            }
        }
    }
    for (auto *optExt : kOptionalExtensions) {
        for (auto &ext : availableExts) {
            if (strcmp(ext.extensionName, optExt) == 0) {
                enabledExts.push_back(optExt);
                ALOGV("Optional extension enabled: %s", optExt);
                if (strcmp(optExt, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0)
                    _handTrackingAvailable = true;
                if (strcmp(optExt, "XR_LOGITECH_mx_ink_stylus_interaction") == 0)
                    _logitechStylusAvailable = true;
                if (strcmp(optExt, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0)
                    _handAimExtAvailable = true;
                if (strcmp(optExt, XR_EXT_PLANE_DETECTION_EXTENSION_NAME) == 0)
                    _planeDetectionAvailable = true;
                if (strcmp(optExt, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME) == 0)
                    _timespecConversionAvailable = true;
                if (strcmp(optExt, XR_FB_SCENE_EXTENSION_NAME) == 0)
                    _fbSceneAvailable = true;
                if (strcmp(optExt, XR_FB_SPATIAL_ENTITY_EXTENSION_NAME) == 0)
                    _fbSpatialEntityAvailable = true;
                if (strcmp(optExt, XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME) == 0)
                    _fbSpatialQueryAvailable = true;
                if (strcmp(optExt, XR_FB_SCENE_CAPTURE_EXTENSION_NAME) == 0)
                    _fbSceneCaptureAvailable = true;
                if (strcmp(optExt, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0)
                    _eyeGazeAvailable = true;
                if (strcmp(optExt, XR_FB_PASSTHROUGH_EXTENSION_NAME) == 0)
                    _runtimeInfo.passthroughAvailable = true;
                if (strcmp(optExt, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0)
                    _runtimeInfo.displayRefreshRateAvailable = true;
                if (strcmp(optExt, XR_FB_FOVEATION_EXTENSION_NAME) == 0)
                    _foveationAvailable = true;
                if (strcmp(optExt, XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME) == 0)
                    _foveationConfigurationAvailable = true;
                if (strcmp(optExt, "XR_META_foveation_eye_tracked") == 0)
                    _eyeTrackedFoveationAvailable = true;
                if (strcmp(optExt, XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME) == 0)
                    _swapchainUpdateStateAvailable = true;
                if (strcmp(optExt, XR_EXT_LOCAL_FLOOR_EXTENSION_NAME) == 0)
                    _localFloorAvailable = true;
                if (strcmp(optExt, XR_META_BOUNDARY_VISIBILITY_EXTENSION_NAME) == 0)
                    _boundaryVisibilityAvailable = true;
                if (strcmp(optExt, "XR_EXT_hand_interaction") == 0)
                    _handInteractionAvailable = true;
                if (strcmp(optExt, XR_FB_RENDER_MODEL_EXTENSION_NAME) == 0)
                    _renderModelAvailable = true;
                if (strcmp(optExt, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0)
                    _cylinderLayerAvailable = true;
                if (strcmp(optExt, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0)
                    _handMeshAvailable = true;
                if (strcmp(optExt, XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME) == 0)
                    _fbSpatialStorageAvailable = true;
                if (strcmp(optExt, XR_FB_SPATIAL_ENTITY_SHARING_EXTENSION_NAME) == 0)
                    _fbSpatialSharingAvailable = true;
                if (strcmp(optExt, XR_META_SPATIAL_ENTITY_SHARING_EXTENSION_NAME) == 0)
                    _metaSpatialSharingAvailable = true;
                if (strcmp(optExt, XR_META_SPATIAL_ENTITY_GROUP_SHARING_EXTENSION_NAME) == 0)
                    _metaGroupSharingAvailable = true;
                break;
            }
        }
    }
    // PICO controller-interaction extensions (enable-if-enumerated).
    for (uint32_t i = 0; i < kPicoControllerExtensionCount; ++i) {
        for (auto &ext : availableExts) {
            if (strcmp(ext.extensionName, kPicoControllerExtensions[i]) == 0) {
                enabledExts.push_back(kPicoControllerExtensions[i]);
                ALOGV("PICO controller extension enabled: %s", kPicoControllerExtensions[i]);
                if (strcmp(kPicoControllerExtensions[i], "XR_BD_controller_interaction") == 0)
                    _bdControllerAvailable = true;
                if (strcmp(kPicoControllerExtensions[i], "XR_BD_ultra_controller_interaction") == 0)
                    _bdUltraControllerAvailable = true;
                break;
            }
        }
    }

    // ── Create XrInstance ─────────────────────────────────────────────────────
    XrInstanceCreateInfoAndroidKHR androidInfo = {
        XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR
    };
    androidInfo.applicationActivity = _activity;
    androidInfo.applicationVM       = _jvm;

    XrApplicationInfo appInfo = {};
    strncpy(appInfo.applicationName, "ViroReact", XR_MAX_APPLICATION_NAME_SIZE);
    appInfo.applicationVersion = 1;
    strncpy(appInfo.engineName, "ViroRenderer", XR_MAX_ENGINE_NAME_SIZE);
    appInfo.engineVersion      = 1;
    appInfo.apiVersion         = XR_CURRENT_API_VERSION;
    _requestedApiVersion       = appInfo.apiVersion;  // captured for diagnostics

    XrInstanceCreateInfo createInfo = { XR_TYPE_INSTANCE_CREATE_INFO };
    // Only chain XrInstanceCreateInfoAndroidKHR when the extension is enabled.
    // A runtime that did not enumerate it (or rejects the chain, as strict PICO
    // firmware can) must not see a struct referencing it.
    createInfo.next                    = androidCreateInstanceEnabled
                                             ? (const void *)&androidInfo
                                             : nullptr;
    createInfo.applicationInfo         = appInfo;
    createInfo.enabledExtensionCount   = (uint32_t)enabledExts.size();
    createInfo.enabledExtensionNames   = enabledExts.data();

    XrResult createResult = xrCreateInstance(&createInfo, &_instance);
    if (XR_FAILED(createResult)) {
        // xrResultToString needs a valid instance, which we don't have here.
        // The numeric code cross-references against openxr.h's XrResult enum.
        ALOGE("xrCreateInstance failed: XrResult=%d "
              "(androidCreateInstanceEnabled=%d, enabledExtensionCount=%u)",
              (int)createResult, (int)androidCreateInstanceEnabled,
              createInfo.enabledExtensionCount);
        return false;
    }
    ALOGV("xrCreateInstance OK");

    // ── Identify the runtime we bound to ──────────────────────────────────────
    _runtimeInfo.androidCreateInstanceEnabled  = androidCreateInstanceEnabled;
    _runtimeInfo.handTrackingAvailable         = _handTrackingAvailable;
    _runtimeInfo.handAimExtAvailable           = _handAimExtAvailable;
    _runtimeInfo.eyeGazeExtensionAvailable     = _eyeGazeAvailable;
    _runtimeInfo.planeDetectionAvailable       = _planeDetectionAvailable;
    _runtimeInfo.sceneUnderstandingAvailable   = _fbSceneAvailable;
    _runtimeInfo.foveationAvailable            = _foveationAvailable;
    _runtimeInfo.eyeTrackedFoveationAvailable  = _eyeTrackedFoveationAvailable;
    _runtimeInfo.localFloorAvailable           = _localFloorAvailable;
    {
        XrInstanceProperties instanceProps = { XR_TYPE_INSTANCE_PROPERTIES };
        if (XR_SUCCEEDED(xrGetInstanceProperties(_instance, &instanceProps))) {
            strncpy(_runtimeInfo.runtimeName, instanceProps.runtimeName,
                    XR_MAX_RUNTIME_NAME_SIZE - 1);
            _runtimeInfo.apiMajor = XR_VERSION_MAJOR(instanceProps.runtimeVersion);
            _runtimeInfo.apiMinor = XR_VERSION_MINOR(instanceProps.runtimeVersion);
            _runtimeInfo.apiPatch = XR_VERSION_PATCH(instanceProps.runtimeVersion);
            std::string lower(_runtimeInfo.runtimeName);
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (lower.find("pico") != std::string::npos ||
                lower.find("apxr") != std::string::npos) {
                _runtimeInfo.vendor = VROOpenXRVendor::PICO;
            } else if (lower.find("oculus") != std::string::npos ||
                       lower.find("meta")   != std::string::npos) {
                _runtimeInfo.vendor = VROOpenXRVendor::META;
            } else {
                _runtimeInfo.vendor = VROOpenXRVendor::KHRONOS_OTHER;
            }
            ALOGI("OpenXR runtime: \"%s\" v%u.%u.%u vendor=%d "
                  "(passthrough=%d refreshRate=%d handTracking=%d foveation=%d)",
                  _runtimeInfo.runtimeName,
                  _runtimeInfo.apiMajor, _runtimeInfo.apiMinor, _runtimeInfo.apiPatch,
                  (int)_runtimeInfo.vendor,
                  (int)_runtimeInfo.passthroughAvailable,
                  (int)_runtimeInfo.displayRefreshRateAvailable,
                  (int)_runtimeInfo.handTrackingAvailable,
                  (int)_foveationAvailable);
            // Inside the success branch: valid means the fields below it were
            // actually filled. Set unconditionally, a failed query still
            // published an empty runtimeName and 0.0.0, which reads downstream
            // as a runtime that answered rather than one that did not.
            _runtimeInfo.valid = true;
        } else {
            ALOGI("OpenXR: xrGetInstanceProperties failed; runtime info unavailable");
        }
    }

    // ── Get system (HMD) ──────────────────────────────────────────────────────
    XrSystemGetInfo sysInfo = { XR_TYPE_SYSTEM_GET_INFO };
    sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult sysResult = xrGetSystem(_instance, &sysInfo, &_systemId);
    if (XR_FAILED(sysResult)) {
        ALOGE("xrGetSystem failed: XrResult=%d (runtime=\"%s\")",
              (int)sysResult, _runtimeInfo.runtimeName);
        return false;
    }
    ALOGV("xrGetSystem OK  systemId=%llu", (unsigned long long)_systemId);
    // Runtime owns compositor layer capacity; projection and passthrough also
    // consume slots, so each frame recomputes the remaining panel budget.
    XrSystemProperties panelProps = { XR_TYPE_SYSTEM_PROPERTIES };
    if (XR_SUCCEEDED(xrGetSystemProperties(_instance, _systemId, &panelProps))) {
        _maxCompositorLayers = panelProps.graphicsProperties.maxLayerCount;
    }
    ALOGI("[XR-PANEL] compositor maxLayers=%u cylinder=%d",
          _maxCompositorLayers, (int)_cylinderLayerAvailable);

    // ── Probe eye-gaze support ────────────────────────────────────────────────
    // The extension being present doesn't mean the device has eye-tracking
    // hardware (only Quest Pro does). Query the system properties and gate the
    // eye-gaze input source on supportsEyeGazeInteraction, so it stays a no-op
    // on Quest 2 / 3 / 3S.
    if (_eyeGazeAvailable) {
        XrSystemEyeGazeInteractionPropertiesEXT eyeGazeProps = {
            XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT
        };
        XrSystemProperties systemProps = { XR_TYPE_SYSTEM_PROPERTIES };
        systemProps.next = &eyeGazeProps;
        if (XR_SUCCEEDED(xrGetSystemProperties(_instance, _systemId, &systemProps))) {
            _eyeGazeSupported = (eyeGazeProps.supportsEyeGazeInteraction == XR_TRUE);
        }
        ALOGV("Eye-gaze interaction: extension=%d supported=%d",
              (int)_eyeGazeAvailable, (int)_eyeGazeSupported);
    }
    _runtimeInfo.eyeGazeSupported = _eyeGazeSupported;

    if (_boundaryVisibilityAvailable) {
        XrSystemBoundaryVisibilityPropertiesMETA boundaryProps = {
            XR_TYPE_SYSTEM_BOUNDARY_VISIBILITY_PROPERTIES_META
        };
        XrSystemProperties systemProps = { XR_TYPE_SYSTEM_PROPERTIES };
        systemProps.next = &boundaryProps;
        _boundaryVisibilityAvailable =
            XR_SUCCEEDED(xrGetSystemProperties(_instance, _systemId, &systemProps)) &&
            boundaryProps.supportsBoundaryVisibility == XR_TRUE;
    }
    ALOGV("Boundary visibility: supported=%d", (int)_boundaryVisibilityAvailable);

    // XR_FB_render_model: the extension can be enabled on a system that still
    // cannot load models; the system property is the authority.
    if (_renderModelAvailable) {
        XrSystemRenderModelPropertiesFB renderModelProps = {
            XR_TYPE_SYSTEM_RENDER_MODEL_PROPERTIES_FB
        };
        XrSystemProperties systemProps = { XR_TYPE_SYSTEM_PROPERTIES };
        systemProps.next = &renderModelProps;
        _renderModelAvailable =
            XR_SUCCEEDED(xrGetSystemProperties(_instance, _systemId, &systemProps)) &&
            renderModelProps.supportsRenderModelLoading == XR_TRUE;
    }
    ALOGI("[XR-DIAG] XR_FB_render_model: supported=%d", (int)_renderModelAvailable);

    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// EGL context
// ──────────────────────────────────────────────────────────────────────────────

bool VROSceneRendererOpenXR::createEGLContext() {
    _eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (_eglDisplay == EGL_NO_DISPLAY) {
        ALOGE("eglGetDisplay failed");
        return false;
    }

    EGLint major, minor;
    if (!eglInitialize(_eglDisplay, &major, &minor)) {
        ALOGE("eglInitialize failed");
        return false;
    }
    ALOGV("EGL %d.%d", major, minor);

    // Manual config selection — same approach as VROSceneRendererOVR to avoid
    // Android's forced MSAA injection via eglChooseConfig.
    const int MAX_CONFIGS = 1024;
    EGLConfig configs[MAX_CONFIGS];
    EGLint numConfigs = 0;
    eglGetConfigs(_eglDisplay, configs, MAX_CONFIGS, &numConfigs);

    const EGLint wanted[] = {
        EGL_RED_SIZE,   8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE,  8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_NONE
    };

    for (int i = 0; i < numConfigs; ++i) {
        EGLint val = 0;
        eglGetConfigAttrib(_eglDisplay, configs[i], EGL_RENDERABLE_TYPE, &val);
        if (!(val & EGL_OPENGL_ES3_BIT_KHR)) continue;

        eglGetConfigAttrib(_eglDisplay, configs[i], EGL_SURFACE_TYPE, &val);
        if (!(val & EGL_PBUFFER_BIT)) continue;

        bool match = true;
        for (int j = 0; wanted[j] != EGL_NONE; j += 2) {
            eglGetConfigAttrib(_eglDisplay, configs[i], wanted[j], &val);
            if (val != wanted[j + 1]) { match = false; break; }
        }
        if (match) {
            _eglConfig = configs[i];
            break;
        }
    }
    if (!_eglConfig) {
        ALOGE("No suitable EGL config found");
        return false;
    }

    EGLint ctxAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    _eglContext = eglCreateContext(_eglDisplay, _eglConfig, EGL_NO_CONTEXT, ctxAttribs);
    if (_eglContext == EGL_NO_CONTEXT) {
        ALOGE("eglCreateContext failed: 0x%x", eglGetError());
        return false;
    }

    // Tiny pbuffer surface so the context is current during session creation
    EGLint pbAttribs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    _eglSurface = eglCreatePbufferSurface(_eglDisplay, _eglConfig, pbAttribs);
    eglMakeCurrent(_eglDisplay, _eglSurface, _eglSurface, _eglContext);

    ALOGV("EGL context created and current");
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// Session
// ──────────────────────────────────────────────────────────────────────────────

bool VROSceneRendererOpenXR::createSession() {
    // ── Graphics requirements (MANDATORY before xrCreateSession) ──────────────
    // The OpenXR spec requires xrGetOpenGLESGraphicsRequirementsKHR to be called
    // before xrCreateSession or the runtime returns XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING.
    {
        PFN_xrGetOpenGLESGraphicsRequirementsKHR pfnGetReqs = nullptr;
        xrGetInstanceProcAddr(_instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                              (PFN_xrVoidFunction *)&pfnGetReqs);
        if (!pfnGetReqs) {
            ALOGE("xrGetOpenGLESGraphicsRequirementsKHR not found");
            return false;
        }
        XrGraphicsRequirementsOpenGLESKHR reqs = {
            XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR
        };
        XrResult r = pfnGetReqs(_instance, _systemId, &reqs);
        if (XR_FAILED(r)) {
            ALOGE("xrGetOpenGLESGraphicsRequirementsKHR failed: %d", (int)r);
            return false;
        }
        ALOGV("GLES requirements: min=%u.%u max=%u.%u",
              XR_VERSION_MAJOR(reqs.minApiVersionSupported),
              XR_VERSION_MINOR(reqs.minApiVersionSupported),
              XR_VERSION_MAJOR(reqs.maxApiVersionSupported),
              XR_VERSION_MINOR(reqs.maxApiVersionSupported));
    }

    // The EGL context must already be current (createEGLContext called first).
    XrGraphicsBindingOpenGLESAndroidKHR binding = {
        XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR
    };
    binding.display = _eglDisplay;
    binding.config  = _eglConfig;
    binding.context = _eglContext;

    XrSessionCreateInfo sessionInfo = { XR_TYPE_SESSION_CREATE_INFO };
    sessionInfo.next      = &binding;
    sessionInfo.systemId  = _systemId;

    XR_RETURN_FALSE(xrCreateSession(_instance, &sessionInfo, &_session));
    ALOGV("xrCreateSession OK");

    if (!createReferenceSpace()) return false;
    if (!createSwapchains())    return false;
    // Projection and passthrough always hold one slot each; panels get the rest.
    const uint32_t panelLayerBudget =
        _maxCompositorLayers > 2 ? _maxCompositorLayers - 2 : 0;
    _panelCompositor = std::make_unique<VROOpenXRPanelCompositor>(
        _session, _panelSwapchainFormat,
        panelLayerBudget, _cylinderLayerAvailable);
    _layerLimitCap = 0;
    _panelCompositor->setPresentationListener(
        [this](const std::string &id, VROOpenXRPanelPresentation presentation,
               VROOpenXRPanelEvictionReason reason) {
            onCompositorPanelPresentation(id, presentation, reason);
        });

    // "Facts before code": one-shot dump of the runtime's actual capabilities
    // (reference spaces, swapchain formats, requested API version, refresh
    // rates, negotiated extensions) on first device boot. Pure logging.
    logRuntimeDiagnostics();

    // Try to enable passthrough (optional — graceful degradation if unavailable)
    // Resolve the FB entry points only when that extension was enabled.
    // An Android XR runtime may offer passthrough through ALPHA_BLEND alone.
    const bool hasPassthroughLayer = initPassthrough();
    _runtimeInfo.passthroughAvailable = hasPassthroughLayer || _alphaBlendAvailable;
    initBoundaryVisibility();

    // Create the Quest MR (AR) session if a plane source is available. Two
    // sources are tried; planes are reported in _appSpace so anchors land in
    // the same world frame as rendered content:
    //   • XR_EXT_plane_detection — cross-vendor real-time (absent on Meta runtime)
    //   • XR_FB_scene + spatial_entity(_query) — Meta room model (Space Setup)
    bool fbSceneUsable = _fbSceneAvailable && _fbSpatialEntityAvailable &&
                         _fbSpatialQueryAvailable;
    if (_planeDetectionAvailable || fbSceneUsable) {
        _arSession = std::make_shared<VROARSessionOpenXR>();
        bool ext = _planeDetectionAvailable &&
                   _arSession->initPlaneDetection(_instance, _session, _appSpace);
        // Shared frames mark anchors STORABLE (FB_spatial_entity_storage) and
        // SHARABLE (FB_spatial_entity_sharing), then share them to a group
        // (META_spatial_entity_sharing + META_spatial_entity_group_sharing).
        _arSession->setSharedFrameExtensionsEnabled(
            _fbSpatialStorageAvailable && _fbSpatialSharingAvailable &&
            _metaSpatialSharingAvailable && _metaGroupSharingAvailable);
        bool fb  = fbSceneUsable &&
                   _arSession->initSceneDetection(_instance, _session, _appSpace);
        if (!ext && !fb) {
            ALOGW("No usable plane source initialised — AR-on-Quest planes disabled");
            _arSession.reset();
        } else {
            ALOGV("AR plane source: EXT=%d FB_scene=%d", (int)ext, (int)fb);
        }
        // Space Setup on request. Only with the room model: the planes it makes
        // reach the scene through the XR_FB_scene query, and without that query
        // a completed Space Setup would change nothing the app can see.
        if (_arSession && fb && _fbSceneCaptureAvailable) {
            _arSession->initSceneCapture();
        }
        if (_arSession) {
            // Recording pairs each passthrough camera frame with the head pose at its timestamp.
            if (_timespecConversionAvailable) {
                xrGetInstanceProcAddr(_instance, "xrConvertTimespecTimeToTimeKHR",
                                      (PFN_xrVoidFunction *)&_xrConvertTimespecTimeToTime);
            }
            _arSession->setHeadLocator([this](int64_t ns, float out[7]) {
                return locateHeadAtMonotonicNs(ns, out);
            });
        }
    }

    _planeDetectionStatus.store(_arSession ? kPlaneDetectionActive : kPlaneDetectionNone);
    return true;
}

bool VROSceneRendererOpenXR::initHandTracking() {
    if (!_handTrackingAvailable || !_inputController) return false;
    bool ok = _inputController->initHandTracking(_instance, _session, _handAimExtAvailable);
    ALOGV("Hand tracking init: %s (aim ext: %s)", ok ? "OK" : "FAILED",
          _handAimExtAvailable ? "yes" : "no");
    return ok;
}

// Report whether a reference-space type is enumerated by the runtime this frame.
static bool referenceSpaceEnumerated(XrSession session, XrReferenceSpaceType want) {
    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateReferenceSpaces(session, 0, &count, nullptr)) || count == 0) {
        return false;
    }
    std::vector<XrReferenceSpaceType> spaces(count);
    if (XR_FAILED(xrEnumerateReferenceSpaces(session, count, &count, spaces.data()))) {
        return false;
    }
    for (XrReferenceSpaceType s : spaces) {
        if (s == want) return true;
    }
    return false;
}

// Re-arm the one-shot floor diagnostic. Any app-space rebuild (origin switch,
// recenter, session restart) invalidates the previous sample, and those are the
// cases where the measurement is most worth having.
void VROSceneRendererOpenXR::resetFloorDiagnostic() {
    _loggedEyeHeight = false;
    _floorDiagFrames = 0;
}

bool VROSceneRendererOpenXR::deriveFloorOffset(XrTime time, float *outOffsetY) {
    // Emulate LOCAL_FLOOR (per the XR_EXT_local_floor spec text) by locating the
    // STAGE space against LOCAL: STAGE's origin sits on the physical floor, so
    // its Y in LOCAL is the negative floor height. Requires both spaces and a
    // valid position this frame.
    if (!referenceSpaceEnumerated(_session, XR_REFERENCE_SPACE_TYPE_STAGE) ||
        !referenceSpaceEnumerated(_session, XR_REFERENCE_SPACE_TYPE_LOCAL)) {
        return false;
    }
    XrSpace localSpace = XR_NULL_HANDLE, stageSpace = XR_NULL_HANDLE;
    XrReferenceSpaceCreateInfo info = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    info.poseInReferenceSpace = { {0, 0, 0, 1}, {0, 0, 0} };
    info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (XR_FAILED(xrCreateReferenceSpace(_session, &info, &localSpace))) {
        return false;
    }
    info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    if (XR_FAILED(xrCreateReferenceSpace(_session, &info, &stageSpace))) {
        xrDestroySpace(localSpace);
        return false;
    }

    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    XrResult r = xrLocateSpace(stageSpace, localSpace, time, &loc);
    xrDestroySpace(stageSpace);
    xrDestroySpace(localSpace);

    if (XR_FAILED(r) || !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
        return false;
    }
    // STAGE origin is on the floor; its Y in LOCAL is negative. The floor is
    // that far below the eye-level origin.
    *outOffsetY = -loc.pose.position.y;
    return true;
}

bool VROSceneRendererOpenXR::buildReferenceSpace(VROTrackingOrigin origin,
                                                 XrSpace *outSpace,
                                                 XrReferenceSpaceType *outType,
                                                 XrPosef *outPose) {
    XrReferenceSpaceCreateInfo spaceInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    spaceInfo.poseInReferenceSpace = { {0, 0, 0, 1}, {0, 0, 0} };  // identity

    if (origin == VROTrackingOrigin::Floor) {
        // Rung 1: native LOCAL_FLOOR when the runtime enumerates it — except on PICO.
        //
        // PICO enumerates LOCAL_FLOOR and xrLocateViews against it returns correct
        // floor-relative poses (measured on a 4 Ultra: eye Y 1.594 m above the origin).
        // Its compositor does not agree. The runtime keeps the app's *global* tracking
        // origin at EYELEVEL and carries floor level as a global Y delta — logcat says
        //   APxrRuntime: pxr_set_trackingorigin level type 0, xrEnableFloorLevel 1
        // where type 0 is EYELEVEL — so the projection layer is composited as though
        // its poses were eye-level, and the world floats one LOCAL-to-floor distance
        // above the physical floor. Device-confirmed: the ground rendered at waist
        // height, matching the 1.059 m STAGE probe rather than the 1.594 m eye height.
        //
        // Baking the same offset into a LOCAL space (rung 2) keeps the query path and
        // the compositor in one frame, so both agree on where the floor is.
        const bool useNativeLocalFloor =
            _localFloorAvailable && _runtimeInfo.vendor != VROOpenXRVendor::PICO;
        if (useNativeLocalFloor &&
            referenceSpaceEnumerated(_session, XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR)) {
            spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR;
            XrResult r = xrCreateReferenceSpace(_session, &spaceInfo, outSpace);
            if (XR_SUCCEEDED(r)) {
                *outType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR;
                *outPose = spaceInfo.poseInReferenceSpace;
                _floorOffsetY = 0.0f;
                _floorOriginPending = false;
                ALOGI("Reference space: LOCAL_FLOOR (native floor origin)");
                return true;
            }
            ALOGW("LOCAL_FLOOR create failed (%d); falling back to STAGE emulation", r);
        }
        // Rung 2: emulate — offset a LOCAL space down to the STAGE floor height.
        float offsetY = 0.0f;
        if (deriveFloorOffset(_lastPredictedDisplayTime, &offsetY)) {
            spaceInfo.referenceSpaceType   = XR_REFERENCE_SPACE_TYPE_LOCAL;
            // poseInReferenceSpace is the NEW origin's pose within LOCAL, and the
            // floor sits offsetY *below* that origin — so this Y is negative. With
            // +offsetY the emulated floor lands offsetY above LOCAL, i.e. roughly two
            // floor-heights above the real floor. Dormant wherever LOCAL_FLOOR is
            // enumerated (rung 1 wins), and wrong everywhere it is not.
            spaceInfo.poseInReferenceSpace.position.y = -offsetY;
            XrResult r = xrCreateReferenceSpace(_session, &spaceInfo, outSpace);
            if (XR_SUCCEEDED(r)) {
                *outType = XR_REFERENCE_SPACE_TYPE_LOCAL;
                *outPose = spaceInfo.poseInReferenceSpace;
                _floorOffsetY = offsetY;
                _floorOriginPending = false;
                ALOGI("Reference space: LOCAL offset %.3f m (STAGE-emulated floor)", offsetY);
                return true;
            }
            ALOGW("Emulated floor space create failed (%d); staying eye-level", r);
        } else {
            // Rung 3: neither source available. Do not guess a human height —
            // stay eye-level and let the JS layer report the downgrade.
            // STAGE is not locatable this early — PICO doesn't publish it until a few
            // frames into the session. Stay eye-level for now, but flag that the floor
            // is still owed so renderFrame retries once STAGE comes up, instead of
            // stranding the world a head-height high for the whole session.
            _floorOriginPending = true;
            ALOGW("Floor origin requested but neither LOCAL_FLOOR nor STAGE is "
                  "available yet; eye-level for now, will retry per-frame");
        }
    }

    // Eye origin (and every Floor fallthrough): plain LOCAL.
    spaceInfo.referenceSpaceType   = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace = { {0, 0, 0, 1}, {0, 0, 0} };
    XrResult r = xrCreateReferenceSpace(_session, &spaceInfo, outSpace);
    if (XR_FAILED(r)) {
        ALOGE("LOCAL reference space creation failed: %d", r);
        return false;
    }
    *outType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    *outPose = spaceInfo.poseInReferenceSpace;
    _floorOffsetY = 0.0f;
    ALOGI("Reference space: LOCAL (eye-level origin)");
    return true;
}

XrSpace VROSceneRendererOpenXR::installAppSpace(XrSpace space, XrReferenceSpaceType type,
                                                const XrPosef &pose) {
    XrSpace old   = _appSpace;
    _appSpace     = space;
    _appSpaceType = type;
    _spaceOffset  = pose;
    if (_arSession) {
        _arSession->replaceBaseSpace(space);
    }
    resetFloorDiagnostic();
    return old;
}

bool VROSceneRendererOpenXR::createReferenceSpace() {
    // Default (Eye) matches every other Viro platform: origin at head level at
    // session start. STAGE placed Y=0 on the floor (~1.6 m below the eye), which
    // dropped content at world (0,0,-2) ~39° below the horizon on Quest 3. Floor
    // origin is opt-in via setTrackingOrigin and resolved by buildReferenceSpace.
    //
    // PICO and Meta exception: unless JS has explicitly chosen an origin, these
    // runtimes default to Floor. Both are standing/room-scale-first. PICO's
    // 4 Ultra enumerates a native LOCAL_FLOOR (verified on device). On Meta
    // Horizon (Quest, and Meta VR glasses on the same runtime) the eye-level
    // default put the app's floor at chest height. buildReferenceSpace still
    // walks LOCAL_FLOOR -> STAGE-emulated -> eye, so a runtime without either
    // floor source stays eye-level. A `trackingOrigin` prop from JS still wins
    // via _trackingOriginExplicit. Other runtimes keep the Eye default.
    const bool floorFirstVendor = _runtimeInfo.vendor == VROOpenXRVendor::PICO ||
                                  _runtimeInfo.vendor == VROOpenXRVendor::META;
    if (!_trackingOriginExplicit && floorFirstVendor) {
        _trackingOrigin = VROTrackingOrigin::Floor;
        ALOGI("[XR-DIAG] %s detected — defaulting tracking origin to Floor",
              _runtimeInfo.vendor == VROOpenXRVendor::PICO ? "PICO" : "Meta");
    }
    XrSpace space = XR_NULL_HANDLE;
    XrReferenceSpaceType type = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XrPosef pose = { {0, 0, 0, 1}, {0, 0, 0} };
    if (!buildReferenceSpace(_trackingOrigin, &space, &type, &pose)) {
        return false;
    }
    XrSpace old = installAppSpace(space, type, pose);
    if (old != XR_NULL_HANDLE) xrDestroySpace(old);
    _roomMovePending = false;
    return true;
}

// Called on the JNI caller's thread (ViroViewOpenXR.setTrackingOrigin, driven by
// the JS `trackingOrigin` prop), which is not the render thread.
void VROSceneRendererOpenXR::setTrackingOrigin(VROTrackingOrigin origin) {
    // Before session start nothing is reading _appSpace, so record the choice
    // inline: createReferenceSpace must see it, and it runs before the first
    // renderFrame drains the renderer queue.
    if (_session == XR_NULL_HANDLE) {
        _trackingOriginExplicit = true;
        _trackingOrigin         = origin;
        return;
    }
    // With a live session the render thread is locating views against _appSpace
    // this very frame, so the rebuild — and the xrDestroySpace of the handle it
    // replaces — has to happen on that thread. Doing it here would free a space
    // mid-frame while xrLocateViews holds it.
    std::shared_ptr<VROSceneRendererOpenXR> shared = shared_from_this();
    VROPlatformDispatchAsyncRenderer([shared, origin] {
        shared->applyTrackingOrigin(origin);
    });
}

// Render thread only.
void VROSceneRendererOpenXR::applyTrackingOrigin(VROTrackingOrigin origin) {
    _trackingOriginExplicit = true;
    if (origin == _trackingOrigin && _appSpace != XR_NULL_HANDLE) {
        return;
    }
    _trackingOrigin = origin;
    XrSpace newSpace = XR_NULL_HANDLE;
    XrReferenceSpaceType newType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XrPosef newPose = { {0, 0, 0, 1}, {0, 0, 0} };
    if (!buildReferenceSpace(origin, &newSpace, &newType, &newPose)) {
        return;  // build logged; keep the existing space
    }
    XrSpace old = installAppSpace(newSpace, newType, newPose);
    if (old != XR_NULL_HANDLE) {
        xrDestroySpace(old);
    }
}

bool VROSceneRendererOpenXR::createSwapchains() {
    // Enumerate view configuration (stereo: 2 views)
    uint32_t viewCount = 0;
    xrEnumerateViewConfigurationViews(_instance, _systemId,
                                       XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                       0, &viewCount, nullptr);
    if (viewCount != 2) {
        ALOGE("Expected 2 views, got %u", viewCount);
        return false;
    }
    std::vector<XrViewConfigurationView> viewConfigs(viewCount,
        { XR_TYPE_VIEW_CONFIGURATION_VIEW });
    xrEnumerateViewConfigurationViews(_instance, _systemId,
                                       XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                       viewCount, &viewCount, viewConfigs.data());

    // Enumerate environment blend modes. Runtimes without XR_FB_passthrough
    // (Android XR, Snapdragon Spaces glasses) composite the real world behind
    // the projection layer when ALPHA_BLEND is submitted — the passthrough
    // "layer" is implicit. OPAQUE is always supported per spec.
    {
        uint32_t blendCount = 0;
        xrEnumerateEnvironmentBlendModes(_instance, _systemId,
                                         XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                         0, &blendCount, nullptr);
        if (blendCount > 0) {
            std::vector<XrEnvironmentBlendMode> modes(blendCount);
            xrEnumerateEnvironmentBlendModes(_instance, _systemId,
                                             XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                             blendCount, &blendCount, modes.data());
            for (auto mode : modes) {
                if (mode == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
                    _alphaBlendAvailable = true;
                }
            }
        }
        ALOGV("Environment blend modes enumerated: alpha_blend=%s",
              _alphaBlendAvailable ? "yes" : "no");
    }

    // Choose swapchain format: prefer sRGB, fall back to RGBA8
    uint32_t fmtCount = 0;
    xrEnumerateSwapchainFormats(_session, 0, &fmtCount, nullptr);
    std::vector<int64_t> formats(fmtCount);
    xrEnumerateSwapchainFormats(_session, fmtCount, &fmtCount, formats.data());

    int64_t chosenFormat = GL_RGBA8;
    for (int64_t f : formats) {
        if (f == GL_SRGB8_ALPHA8_EXT) { chosenFormat = f; break; }
    }
    _panelSwapchainFormat = chosenFormat;
    ALOGI("Swapchain format: 0x%llx (%s)", (long long)chosenFormat,
          chosenFormat == GL_SRGB8_ALPHA8_EXT ? "sRGB" : "linear RGBA8");

    // The colour mode must track the format actually chosen, not a constant: an
    // sRGB swapchain encodes gamma on write (render Linear), a plain RGBA8 one
    // does not (render NonLinear, else the image is too dark). PICO firmware
    // that enumerates no sRGB format takes the RGBA8 branch.
    if (_openxrDriver) {
        _openxrDriver->setColorRenderingMode(chosenFormat == GL_SRGB8_ALPHA8_EXT
                                                 ? VROColorRenderingMode::Linear
                                                 : VROColorRenderingMode::NonLinear);
    }

    // Create one swapchain per eye
    for (uint32_t eye = 0; eye < 2; ++eye) {
        auto &view  = viewConfigs[eye];
        auto &sc    = _swapchains[eye];

        // Render above the recommended size. The recommended rect is tuned
        // for 3D scenes; flat UI panels with small text alias and blur at
        // that density. The scale comes from _renderQuality (default 1.3x)
        // and is clamped per axis to [1, max / recommended]. Everything
        // downstream (viewport, scissor, render targets, the projection
        // layer's imageRect) reads sc.width/sc.height.
        const VROEyeBufferResolution res = VROResolveEyeBufferSize(
            _renderQuality.eyeBufferScale,
            view.recommendedImageRectWidth, view.recommendedImageRectHeight,
            view.maxImageRectWidth, view.maxImageRectHeight);
        sc.width  = res.width;
        sc.height = res.height;
        ALOGI("Eye %u: recommended %ux%u, max %ux%u, scale requested %.3f%s, "
              "applied %.3fx%.3f, size requested %ux%u, clamped %ux%u, rendering %ux%u",
              eye,
              view.recommendedImageRectWidth, view.recommendedImageRectHeight,
              view.maxImageRectWidth, view.maxImageRectHeight,
              res.requestedScale, res.rejectedNonFinite ? " (non-finite request rejected)" : "",
              res.scaleX, res.scaleY,
              res.requestedWidth, res.requestedHeight,
              res.width, res.height,
              sc.width, sc.height);

        XrSwapchainCreateInfo scInfo = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
        scInfo.usageFlags  = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                              XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        scInfo.format      = chosenFormat;
        scInfo.sampleCount = view.recommendedSwapchainSampleCount;
        scInfo.width       = sc.width;
        scInfo.height      = sc.height;
        scInfo.faceCount   = 1;
        scInfo.arraySize   = 1;
        scInfo.mipCount    = 1;

        XR_RETURN_FALSE(xrCreateSwapchain(_session, &scInfo, &sc.handle));
        ++sLiveEyeSwapchains;

        // Enumerate swapchain images (GL textures)
        uint32_t imgCount = 0;
        xrEnumerateSwapchainImages(sc.handle, 0, &imgCount, nullptr);
        sc.images.resize(imgCount, { XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR });
        xrEnumerateSwapchainImages(sc.handle, imgCount, &imgCount,
            reinterpret_cast<XrSwapchainImageBaseHeader *>(sc.images.data()));

        ALOGV("Eye %u: swapchain %ux%u  %u images", eye, sc.width, sc.height, imgCount);
    }
    ALOGI("OpenXR eye swapchains: live=%d (session created)", sLiveEyeSwapchains.load());

    // Initialise fixed foveation once swapchains exist. Non-fatal on failure:
    // a runtime without FB_foveation simply renders unfoveated.
    // setFoveationLevel chains XrFoveationLevelProfileCreateInfoFB, which comes
    // from XR_FB_foveation_configuration, so all three extensions are required.
    if (_foveationAvailable && _foveationConfigurationAvailable &&
        _swapchainUpdateStateAvailable) {
        if (initFoveation()) {
            // Default LOW + dynamic keeps the periphery of panel text legible;
            // the larger eye buffer still leaves GPU headroom on Quest 3S. The
            // manifest or ViroViewOpenXR can pick another startup level, and
            // setFoveationLevel() changes it at runtime.
            setFoveationLevel(_renderQuality.foveationLevel,
                              _renderQuality.foveationDynamic);
        }
    }
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// Runtime diagnostics (one-shot, pure logging — no state change)
// ──────────────────────────────────────────────────────────────────────────────

// Human-readable name for a reference-space type; numeric fallback for anything
// this build does not recognise. `scratch` backs the numeric case.
static const char *xrReferenceSpaceName(XrReferenceSpaceType type,
                                        char *scratch, size_t scratchLen) {
    switch (type) {
        case XR_REFERENCE_SPACE_TYPE_VIEW:        return "VIEW";
        case XR_REFERENCE_SPACE_TYPE_LOCAL:       return "LOCAL";
        case XR_REFERENCE_SPACE_TYPE_STAGE:       return "STAGE";
        case XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR: return "LOCAL_FLOOR";
        default:
            snprintf(scratch, scratchLen, "0x%x", (unsigned)type);
            return scratch;
    }
}

void VROSceneRendererOpenXR::logRuntimeDiagnostics() {
    // ── Runtime identity + API versions ───────────────────────────────────────
    ALOGI("[XR-DIAG] runtime=\"%s\" vendor=%d runtimeVersion=%u.%u.%u requestedApi=%u.%u.%u",
          _runtimeInfo.runtimeName, (int)_runtimeInfo.vendor,
          _runtimeInfo.apiMajor, _runtimeInfo.apiMinor, _runtimeInfo.apiPatch,
          (unsigned)XR_VERSION_MAJOR(_requestedApiVersion),
          (unsigned)XR_VERSION_MINOR(_requestedApiVersion),
          (unsigned)XR_VERSION_PATCH(_requestedApiVersion));

    // ── Enumerated reference spaces ───────────────────────────────────────────
    {
        uint32_t count = 0;
        bool localFloorPresent = false;
        if (XR_SUCCEEDED(xrEnumerateReferenceSpaces(_session, 0, &count, nullptr)) &&
            count > 0) {
            std::vector<XrReferenceSpaceType> spaces(count);
            if (XR_SUCCEEDED(xrEnumerateReferenceSpaces(_session, count, &count,
                                                        spaces.data()))) {
                for (XrReferenceSpaceType s : spaces) {
                    char scratch[16];
                    ALOGI("[XR-DIAG] reference space: %s",
                          xrReferenceSpaceName(s, scratch, sizeof(scratch)));
                    if (s == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR) {
                        localFloorPresent = true;
                    }
                }
            }
        } else {
            ALOGI("[XR-DIAG] reference spaces: none enumerated");
        }
        ALOGI("[XR-DIAG] LOCAL_FLOOR present: %s", localFloorPresent ? "yes" : "no");
    }

    // ── Enumerated swapchain formats ──────────────────────────────────────────
    // createSwapchains() logs the exact value it selected; here we dump the full
    // list the runtime offered and note which branch the chooser would take.
    {
        uint32_t fmtCount = 0;
        xrEnumerateSwapchainFormats(_session, 0, &fmtCount, nullptr);
        std::vector<int64_t> formats(fmtCount);
        if (fmtCount > 0) {
            xrEnumerateSwapchainFormats(_session, fmtCount, &fmtCount, formats.data());
        }
        bool haveSrgb = false;
        for (int64_t f : formats) {
            ALOGI("[XR-DIAG] swapchain format: 0x%llx", (long long)f);
            if (f == GL_SRGB8_ALPHA8_EXT) haveSrgb = true;
        }
        ALOGI("[XR-DIAG] swapchain format chosen: %s",
              haveSrgb ? "GL_SRGB8_ALPHA8_EXT" : "GL_RGBA8");
    }

    // ── Capability flags (already tracked; read, do not recompute) ────────────
    auto yn = [](bool b) { return b ? "yes" : "no"; };
    ALOGI("[XR-DIAG] caps: localFloor=%s handTracking=%s handAim=%s passthrough=%s "
          "planeDetection=%s fbScene=%s eyeGaze=%s foveation=%s displayRefreshRate=%s",
          yn(_localFloorAvailable), yn(_runtimeInfo.handTrackingAvailable),
          yn(_runtimeInfo.handAimExtAvailable), yn(_runtimeInfo.passthroughAvailable),
          yn(_planeDetectionAvailable), yn(_fbSceneAvailable), yn(_eyeGazeAvailable),
          yn(_foveationAvailable), yn(_runtimeInfo.displayRefreshRateAvailable));

    // ── Display refresh rates (XR_FB_display_refresh_rate) ────────────────────
    // Read-only: enumerate + current. This dump never calls
    // xrRequestDisplayRefreshRateFB; the only request is the opt-in one in
    // applyDisplayRefreshRate(), made after xrBeginSession.
    if (_runtimeInfo.displayRefreshRateAvailable) {
        PFN_xrEnumerateDisplayRefreshRatesFB pfnEnumRates = nullptr;
        PFN_xrGetDisplayRefreshRateFB        pfnGetRate   = nullptr;
        xrGetInstanceProcAddr(_instance, "xrEnumerateDisplayRefreshRatesFB",
                              (PFN_xrVoidFunction *)&pfnEnumRates);
        xrGetInstanceProcAddr(_instance, "xrGetDisplayRefreshRateFB",
                              (PFN_xrVoidFunction *)&pfnGetRate);
        if (pfnEnumRates) {
            uint32_t rateCount = 0;
            if (XR_SUCCEEDED(pfnEnumRates(_session, 0, &rateCount, nullptr)) &&
                rateCount > 0) {
                std::vector<float> rates(rateCount);
                if (XR_SUCCEEDED(pfnEnumRates(_session, rateCount, &rateCount,
                                              rates.data()))) {
                    for (float r : rates) {
                        ALOGI("[XR-DIAG] display refresh rate: %.2f Hz", r);
                    }
                }
            }
        }
        if (pfnGetRate) {
            float current = 0.0f;
            if (XR_SUCCEEDED(pfnGetRate(_session, &current))) {
                ALOGI("[XR-DIAG] display refresh rate current: %.2f Hz", current);
            }
        }
    } else {
        ALOGI("[XR-DIAG] display refresh rate: ext absent");
    }
}

// ── Display refresh rate (XR_FB_display_refresh_rate) ─────────────────────────
// The spec (OpenXR 1.1, XR_FB_display_refresh_rate) defines the request as a
// hint: the runtime may keep another rate, it rejects any value outside
// xrEnumerateDisplayRefreshRatesFB with XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB,
// and the extension must be enabled before any of these calls. So the rate
// comes from the enumeration, the result and the rate the runtime reports
// afterwards are both logged, and nothing here can fail the session.
void VROSceneRendererOpenXR::applyDisplayRefreshRate() {
    const VRODisplayRefreshRateRequest &request = _renderQuality.displayRefreshRate;
    if (request.mode == VRODisplayRefreshRateMode::NONE) {
        return;  // default: the runtime keeps its rate, no OpenXR call
    }
    char requested[32];
    if (request.mode == VRODisplayRefreshRateMode::HIGHEST) {
        std::snprintf(requested, sizeof(requested), "highest");
    } else {
        std::snprintf(requested, sizeof(requested), "%.2f Hz", request.hz);
    }

    if (!_runtimeInfo.displayRefreshRateAvailable) {
        ALOGW("[XR-QUALITY] display refresh rate: requested %s, chosen none: "
              "XR_FB_display_refresh_rate is not enabled; keeping the runtime rate",
              requested);
        return;
    }

    PFN_xrEnumerateDisplayRefreshRatesFB pfnEnumRates = nullptr;
    PFN_xrGetDisplayRefreshRateFB        pfnGetRate   = nullptr;
    PFN_xrRequestDisplayRefreshRateFB    pfnRequest   = nullptr;
    xrGetInstanceProcAddr(_instance, "xrEnumerateDisplayRefreshRatesFB",
                          (PFN_xrVoidFunction *)&pfnEnumRates);
    xrGetInstanceProcAddr(_instance, "xrGetDisplayRefreshRateFB",
                          (PFN_xrVoidFunction *)&pfnGetRate);
    xrGetInstanceProcAddr(_instance, "xrRequestDisplayRefreshRateFB",
                          (PFN_xrVoidFunction *)&pfnRequest);
    if (!pfnEnumRates || !pfnGetRate || !pfnRequest) {
        ALOGW("[XR-QUALITY] display refresh rate: requested %s, chosen none: "
              "extension functions not loaded; keeping the runtime rate", requested);
        return;
    }

    std::vector<float> rates;
    uint32_t rateCount = 0;
    XrResult enumResult = pfnEnumRates(_session, 0, &rateCount, nullptr);
    if (XR_SUCCEEDED(enumResult) && rateCount > 0) {
        rates.resize(rateCount);
        enumResult = pfnEnumRates(_session, rateCount, &rateCount, rates.data());
        rates.resize(XR_SUCCEEDED(enumResult) ? rateCount : 0);
    }
    if (XR_FAILED(enumResult)) {
        ALOGW("[XR-QUALITY] display refresh rate: requested %s, chosen none: "
              "xrEnumerateDisplayRefreshRatesFB result=%d; keeping the runtime rate",
              requested, (int)enumResult);
        return;
    }

    const VRODisplayRefreshRateChoice choice =
        VROPickDisplayRefreshRate(request, rates.data(), rates.size());
    switch (choice.outcome) {
        case VRODisplayRefreshRateOutcome::INVALID_REQUEST:
            ALOGW("[XR-QUALITY] display refresh rate: requested %s, chosen none: "
                  "not a positive finite rate; keeping the runtime rate", requested);
            return;
        case VRODisplayRefreshRateOutcome::NO_SUPPORTED_RATES:
            ALOGW("[XR-QUALITY] display refresh rate: requested %s, chosen none: "
                  "the runtime enumerated no rates; keeping the runtime rate", requested);
            return;
        case VRODisplayRefreshRateOutcome::BELOW_ALL_RATES:
            ALOGW("[XR-QUALITY] display refresh rate: %s is below every supported rate; "
                  "using the lowest, %.2f Hz", requested, choice.rateHz);
            break;
        case VRODisplayRefreshRateOutcome::NO_REQUEST:
        case VRODisplayRefreshRateOutcome::CHOSEN:
            break;
    }
    if (!choice.shouldRequest()) {
        return;
    }

    const XrResult requestResult = pfnRequest(_session, choice.rateHz);
    float current = 0.0f;
    const XrResult getResult = pfnGetRate(_session, &current);
    char currentText[32];
    if (XR_SUCCEEDED(getResult)) {
        std::snprintf(currentText, sizeof(currentText), "%.2f Hz", current);
    } else {
        std::snprintf(currentText, sizeof(currentText), "unknown (result=%d)", (int)getResult);
    }
    // The current rate can still read the old value here: the switch is
    // asynchronous and XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB
    // reports when it lands.
    if (XR_SUCCEEDED(requestResult)) {
        ALOGI("[XR-QUALITY] display refresh rate: requested %s, chosen %.2f Hz, current %s, "
              "xrRequestDisplayRefreshRateFB result=%d",
              requested, choice.rateHz, currentText, (int)requestResult);
    } else {
        ALOGW("[XR-QUALITY] display refresh rate: requested %s, chosen %.2f Hz, current %s, "
              "xrRequestDisplayRefreshRateFB result=%d; keeping the runtime rate",
              requested, choice.rateHz, currentText, (int)requestResult);
    }
}

// ── Foveation (XR_FB_foveation) ───────────────────────────────────────────────
bool VROSceneRendererOpenXR::initFoveation() {
    auto loadFn = [&](const char *name, void **fn) -> bool {
        XrResult r = xrGetInstanceProcAddr(_instance, name, (PFN_xrVoidFunction *)fn);
        if (XR_FAILED(r)) { ALOGW("xrGetInstanceProcAddr('%s') failed: %d", name, (int)r); return false; }
        return (*fn != nullptr);
    };
    bool ok = true;
    ok &= loadFn("xrCreateFoveationProfileFB",  (void **)&_pfnCreateFoveationProfile);
    ok &= loadFn("xrDestroyFoveationProfileFB", (void **)&_pfnDestroyFoveationProfile);
    ok &= loadFn("xrUpdateSwapchainFB",         (void **)&_pfnUpdateSwapchain);
    if (!ok) {
        ALOGW("XR_FB_foveation functions unavailable — foveation disabled");
        _foveationAvailable = false;
        return false;
    }
    ALOGI("Foveation available (eyeTracked=%d)", (int)_eyeTrackedFoveationAvailable);
    return true;
}

bool VROSceneRendererOpenXR::setFoveationLevel(VROFoveationLevel level, bool dynamic) {
    if (!_foveationAvailable || !_foveationConfigurationAvailable ||
        _pfnCreateFoveationProfile == nullptr) return false;

    XrFoveationLevelFB xrLevel;
    switch (level) {
        case VROFoveationLevel::OFF:    xrLevel = XR_FOVEATION_LEVEL_NONE_FB;   break;
        case VROFoveationLevel::LOW:    xrLevel = XR_FOVEATION_LEVEL_LOW_FB;    break;
        case VROFoveationLevel::MEDIUM: xrLevel = XR_FOVEATION_LEVEL_MEDIUM_FB; break;
        case VROFoveationLevel::HIGH:   xrLevel = XR_FOVEATION_LEVEL_HIGH_FB;   break;
        default:                        xrLevel = XR_FOVEATION_LEVEL_MEDIUM_FB; break;
    }

    XrFoveationLevelProfileCreateInfoFB levelInfo = {
        XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB
    };
    levelInfo.level          = xrLevel;
    levelInfo.verticalOffset = 0.0f;
    levelInfo.dynamic        = dynamic ? XR_FOVEATION_DYNAMIC_LEVEL_ENABLED_FB
                                       : XR_FOVEATION_DYNAMIC_DISABLED_FB;

    XrFoveationProfileCreateInfoFB profileInfo = {
        XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB
    };
    profileInfo.next = &levelInfo;

    bool allApplied = true;
    for (uint32_t eye = 0; eye < 2; ++eye) {
        XrFoveationProfileFB profile = XR_NULL_HANDLE;
        XrResult r = _pfnCreateFoveationProfile(_session, &profileInfo, &profile);
        if (XR_FAILED(r)) { ALOGW("xrCreateFoveationProfileFB failed (eye %u): %d", eye, (int)r); allApplied = false; continue; }

        XrSwapchainStateFoveationFB state = { XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB };
        state.profile = profile;
        r = _pfnUpdateSwapchain(_swapchains[eye].handle,
                                reinterpret_cast<XrSwapchainStateBaseHeaderFB *>(&state));
        if (XR_FAILED(r)) { ALOGW("xrUpdateSwapchainFB failed (eye %u): %d", eye, (int)r); allApplied = false; }

        _pfnDestroyFoveationProfile(profile);
    }
    ALOGI("Foveation set: level=%d dynamic=%d applied=%d", (int)level, (int)dynamic, (int)allApplied);
    return allApplied;
}

// ── Passthrough (XR_FB_passthrough) ───────────────────────────────────────────
bool VROSceneRendererOpenXR::initPassthrough() {
    // Extension functions are NOT direct API calls; they are loaded through
    // xrGetInstanceProcAddr, which only succeeds for extensions enabled at
    // instance creation. Check the enable flag first instead of relying on that
    // lookup failing on runtimes without XR_FB_passthrough.
    if (!_runtimeInfo.passthroughAvailable) {
        ALOGV("XR_FB_passthrough not enabled; passthrough disabled");
        return false;
    }

    auto loadFn = [&](const char *name, void **fn) -> bool {
        XrResult r = xrGetInstanceProcAddr(_instance, name, (PFN_xrVoidFunction *)fn);
        if (XR_FAILED(r)) {
            ALOGW("xrGetInstanceProcAddr('%s') failed: %d", name, (int)r);
            return false;
        }
        return (*fn != nullptr);
    };

    bool ok = true;
    ok &= loadFn("xrCreatePassthroughFB",       (void **)&_pfnCreatePassthrough);
    ok &= loadFn("xrDestroyPassthroughFB",      (void **)&_pfnDestroyPassthrough);
    ok &= loadFn("xrPassthroughStartFB",        (void **)&_pfnPassthroughStart);
    ok &= loadFn("xrPassthroughPauseFB",        (void **)&_pfnPassthroughPause);
    ok &= loadFn("xrCreatePassthroughLayerFB",  (void **)&_pfnCreatePassthroughLayer);
    ok &= loadFn("xrDestroyPassthroughLayerFB", (void **)&_pfnDestroyPassthroughLayer);
    ok &= loadFn("xrPassthroughLayerResumeFB",  (void **)&_pfnPassthroughLayerResume);
    ok &= loadFn("xrPassthroughLayerPauseFB",   (void **)&_pfnPassthroughLayerPause);
    // Style is optional — don't fail init if it's missing (older runtimes).
    loadFn("xrPassthroughLayerSetStyleFB",      (void **)&_pfnPassthroughLayerSetStyle);

    if (!ok) {
        ALOGW("XR_FB_passthrough functions not fully available — passthrough disabled");
        return false;
    }

    // Create the XrPassthroughFB handle. Do NOT set the running-at-creation flag
    // so passthrough starts in paused state — enabled only on demand.
    XrPassthroughCreateInfoFB ptInfo = { XR_TYPE_PASSTHROUGH_CREATE_INFO_FB };
    ptInfo.flags = 0;
    XrResult r = _pfnCreatePassthrough(_session, &ptInfo, &_passthrough);
    if (XR_FAILED(r)) {
        ALOGE("xrCreatePassthroughFB failed: %d", (int)r);
        return false;
    }

    // Create a full-reconstruction layer. The layer itself starts running
    // (XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB) but we immediately pause it;
    // this avoids a stop/start round-trip on first enable.
    XrPassthroughLayerCreateInfoFB layerInfo = { XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB };
    layerInfo.passthrough = _passthrough;
    layerInfo.flags       = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
    layerInfo.purpose     = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
    r = _pfnCreatePassthroughLayer(_session, &layerInfo, &_passthroughLayer);
    if (XR_FAILED(r)) {
        ALOGE("xrCreatePassthroughLayerFB failed: %d", (int)r);
        _pfnDestroyPassthrough(_passthrough);
        _passthrough = XR_NULL_HANDLE;
        return false;
    }

    // Pause immediately — layer is ready but not composited until setPassthroughEnabled(true).
    _pfnPassthroughLayerPause(_passthroughLayer);

    ALOGV("XR_FB_passthrough initialised (paused — call setPassthroughEnabled(true) to enable)");
    return true;
}

void VROSceneRendererOpenXR::initBoundaryVisibility() {
    if (!_boundaryVisibilityAvailable) return;
    XrResult r = xrGetInstanceProcAddr(_instance, "xrRequestBoundaryVisibilityMETA",
                                       (PFN_xrVoidFunction *)&_pfnRequestBoundaryVisibility);
    if (XR_FAILED(r)) {
        ALOGW("xrGetInstanceProcAddr('xrRequestBoundaryVisibilityMETA') failed: %d", (int)r);
        _pfnRequestBoundaryVisibility = nullptr;
    }
}

// Called after every xrEndFrame, because suppression is only granted while a
// passthrough layer is being submitted: a request made when passthrough is
// first enabled, before that frame ends, is refused.
void VROSceneRendererOpenXR::updateBoundaryVisibility(bool passthroughSubmitted) {
    if (_pfnRequestBoundaryVisibility == nullptr) return;
    XrBoundaryVisibilityMETA wanted = passthroughSubmitted
        ? XR_BOUNDARY_VISIBILITY_SUPPRESSED_META
        : XR_BOUNDARY_VISIBILITY_NOT_SUPPRESSED_META;
    if (wanted == _boundaryVisibility) return;
    if (_boundaryRequestCooldown > 0) {
        --_boundaryRequestCooldown;
        return;
    }
    // Spaced out, so a runtime that keeps refusing, or keeps reporting the
    // boundary back, is not asked on every frame.
    _boundaryRequestCooldown = 45;

    XrResult r = _pfnRequestBoundaryVisibility(_session, wanted);
    if (r == XR_SUCCESS) {
        _boundaryVisibility = wanted;
        ALOGV("Boundary %s", wanted == XR_BOUNDARY_VISIBILITY_SUPPRESSED_META
                                 ? "suppressed" : "shown");
    } else if (r == XR_BOUNDARY_VISIBILITY_SUPPRESSION_NOT_ALLOWED_META) {
        ALOGV("Boundary suppression not allowed yet, will retry");
    } else {
        ALOGW("xrRequestBoundaryVisibilityMETA(%d) failed: %d", (int)wanted, (int)r);
    }
}

void VROSceneRendererOpenXR::setPassthroughEnabled(bool enabled) {
    if (_passthrough == XR_NULL_HANDLE || _passthroughLayer == XR_NULL_HANDLE) {
        // No XR_FB_passthrough on this runtime. Android XR / Snapdragon Spaces
        // glasses instead composite the real world behind the projection layer
        // when the frame's environment blend mode is ALPHA_BLEND — the flag is
        // enough; xrEndFrame reads _passthroughEnabled + _alphaBlendAvailable.
        if (_alphaBlendAvailable) {
            _passthroughEnabled = enabled;
            if (_inputController) {
                _inputController->setControllerMeshEnabled(!enabled);
            }
            if (_openxrDriver) {
                auto display = _openxrDriver->getOpenXRDisplay();
                if (display) display->setClearAlpha(enabled ? 0.0f : 1.0f);
            }
            ALOGV("setPassthroughEnabled: %s (ALPHA_BLEND path)",
                  enabled ? "true" : "false");
            return;
        }
        ALOGW("setPassthroughEnabled(%s): no passthrough path on this device",
              enabled ? "true" : "false");
        _passthroughEnabled = false;
        return;
    }

    if (enabled) {
        // Ensure the passthrough subsystem is running before resuming the layer.
        // Starting it while it runs fails with UNEXPECTED_STATE, which a switch
        // from one AR scene to another would otherwise do.
        if (!_passthroughEnabled) XR_CHECK(_pfnPassthroughStart(_passthrough));
        XR_CHECK(_pfnPassthroughLayerResume(_passthroughLayer));
    } else {
        // Pause the layer first, then pause the subsystem (saves power).
        XR_CHECK(_pfnPassthroughLayerPause(_passthroughLayer));
        XR_CHECK(_pfnPassthroughPause(_passthrough));
    }

    _passthroughEnabled = enabled;
    if (_inputController) {
        _inputController->setControllerMeshEnabled(!enabled);
    }

    // The OpenXR display clears the swapchain opaque (alpha 1) for VR; for
    // passthrough it must clear TRANSPARENT (alpha 0) so empty regions reveal the
    // passthrough layer beneath. This is the authoritative per-frame clear (the
    // base render pass binds the display every frame), so flip it here.
    if (_openxrDriver) {
        auto display = _openxrDriver->getOpenXRDisplay();
        if (display) display->setClearAlpha(enabled ? 0.0f : 1.0f);
    }

    ALOGV("setPassthroughEnabled: %s", enabled ? "true" : "false");
}

void VROSceneRendererOpenXR::setPassthroughStyle(float opacity, float edgeR, float edgeG,
                                                 float edgeB, float edgeA) {
    if (_passthroughLayer == XR_NULL_HANDLE || _pfnPassthroughLayerSetStyle == nullptr) {
        ALOGW("setPassthroughStyle: passthrough layer styling not available");
        return;
    }

    XrPassthroughStyleFB style = { XR_TYPE_PASSTHROUGH_STYLE_FB };
    style.textureOpacityFactor = opacity;          // [0,1]
    style.edgeColor            = { edgeR, edgeG, edgeB, edgeA };  // alpha 0 = no edge

    XrResult r = _pfnPassthroughLayerSetStyle(_passthroughLayer, &style);
    if (XR_FAILED(r)) {
        ALOGW("xrPassthroughLayerSetStyleFB failed: %d", (int)r);
        return;
    }
    ALOGV("setPassthroughStyle: opacity=%.2f edge=(%.2f,%.2f,%.2f,%.2f)",
          opacity, edgeR, edgeG, edgeB, edgeA);
}

void VROSceneRendererOpenXR::triggerHaptic(int hand, float amplitude, float durationSec) {
    // Both halves live here and nowhere else: the input controller owns the
    // vibrate actions, the renderer owns the session xrApplyHapticFeedback
    // needs. Guarded rather than asserted — a call before the session exists is
    // ordinary, not a programming error.
    if (_session == XR_NULL_HANDLE || !_inputController) {
        return;
    }
    // The input controller treats any hand other than 0 as the right hand, so
    // 2 ("both", per ViroViewOpenXR.triggerHaptic) is split here.
    if (hand == 2) {
        _inputController->triggerHaptic(_session, 0, amplitude, durationSec);
        _inputController->triggerHaptic(_session, 1, amplitude, durationSec);
        return;
    }
    _inputController->triggerHaptic(_session, hand, amplitude, durationSec);
}

void VROSceneRendererOpenXR::setHandTrackingEnabled(bool enabled) {
    if (_inputController) {
        _inputController->setHandTrackingEnabled(enabled);
    }
}

void VROSceneRendererOpenXR::setHandUpdateEnabled(bool enabled) {
    if (_handUpdate) {
        _handUpdate->setEnabled(enabled);
    }
}

void VROSceneRendererOpenXR::setHandOcclusionEnabled(bool enabled) {
    if (_handOcclusion) {
        _handOcclusion->setEnabled(enabled);
    }
    ALOGV("setHandOcclusionEnabled: %s", enabled ? "true" : "false");
}

void VROSceneRendererOpenXR::setHandOutlineEnabled(bool enabled) {
    if (_handOcclusion) {
        _handOcclusion->setOutlineEnabled(enabled);
    }
    ALOGV("setHandOutlineEnabled: %s", enabled ? "true" : "false");
}

void VROSceneRendererOpenXR::setHandOcclusionMode(VROHandOcclusionMode mode) {
    if (_handOcclusion) {
        _handOcclusion->setMode(mode);
    }
}

void VROSceneRendererOpenXR::setHandOcclusionInflateMm(float mm) {
    if (_handOcclusion) {
        _handOcclusion->setInflateMm(mm);
    }
}

void VROSceneRendererOpenXR::setSceneController(
        std::shared_ptr<VROSceneController> sceneController) {
    VROSceneRenderer::setSceneController(sceneController);
    attachARSceneIfNeeded(sceneController);
}

void VROSceneRendererOpenXR::setSceneController(
        std::shared_ptr<VROSceneController> sceneController, float seconds,
        VROTimingFunctionType timingFunction) {
    // ViroViewOpenXR drives scene changes through this timed variant.
    VROSceneRenderer::setSceneController(sceneController, seconds, timingFunction);
    attachARSceneIfNeeded(sceneController);
}

void VROSceneRendererOpenXR::attachARSceneIfNeeded(
        std::shared_ptr<VROSceneController> sceneController) {
    // A plain VR scene (VROScene) needs no AR-specific wiring.
    if (!sceneController) {
        ALOGV("attachAR: null sceneController");
        return;
    }
    std::shared_ptr<VROScene> scene = sceneController->getScene();
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(scene);
    ALOGV("attachAR: sceneController set, scene=%p isARScene=%d arSession=%d",
          (void *)scene.get(), (int)(arScene != nullptr), (int)(_arSession != nullptr));
    if (!arScene) {
        return;  // plain VR scene
    }

    // An AR scene on Quest is mixed reality — turn on passthrough so the room is
    // visible behind virtual content. This is independent of plane detection:
    // even when XR_EXT_plane_detection is unavailable, the AR scene still renders
    // over passthrough. (The passthroughEnabled prop can also drive this.)
    setPassthroughEnabled(true);

    // CRITICAL for passthrough to show through: the projection layer is composited
    // over passthrough with ALPHA_BLEND, so empty areas must have alpha 0. The
    // default clear colour is opaque black {0,0,0,1}, which would hide passthrough
    // entirely. Clear transparent so only rendered geometry occludes the room.
    if (_renderer) {
        _renderer->setClearColor({ 0, 0, 0, 0 }, _driver);
    }

    arScene->setDriver(_driver);
    _arScene = arScene;
    pushARTrackingState();

    // Wire the OpenXR AR session to the scene's anchor delegate so onAnchorFound /
    // anchorUpdated / anchorRemoved (and ViroARPlane) fire — mirrors
    // VROSceneRendererARCore. Only possible when plane detection is available.
    if (_arSession) {
        arScene->setARSession(_arSession);
        _arSession->setScene(arScene);
        _arSession->setDelegate(arScene->getSessionDelegate());
        _arSession->run();
        ALOGV("AR scene attached to OpenXR — passthrough + plane detection active");
    } else {
        ALOGV("AR scene attached to OpenXR — passthrough active "
              "(XR_EXT_plane_detection unavailable; no plane anchors)");
    }
}

std::vector<std::shared_ptr<VROARHitTestResult>>
VROSceneRendererOpenXR::performARHitTest(VROVector3f rayOrigin, VROVector3f rayDestination) {
    if (!_arSession) {
        return {};
    }
    return _arSession->performARHitTest(rayOrigin, rayDestination - rayOrigin);
}

std::vector<std::shared_ptr<VROARHitTestResult>>
VROSceneRendererOpenXR::performARHitTestWithRay(VROVector3f ray) {
    if (!_arSession || !_renderer) {
        return {};
    }
    return _arSession->performARHitTest(_renderer->getCamera().getPosition(), ray);
}

void VROSceneRendererOpenXR::pushARTrackingState() {
    std::shared_ptr<VROARScene> arScene = _arScene.lock();
    if (!arScene) {
        return;
    }
    // OpenXR has no ARCore-style tracking enum — the session state machine is
    // the verdict. SYNCHRONIZED and up mean xrLocateViews is returning real
    // poses; anything earlier (or on the way out) is not tracked. Without this
    // the scene sits at its default Unavailable forever: onTrackingUpdated
    // fires once with a loss and JS never hears the recovery.
    switch (_sessionState) {
        case XR_SESSION_STATE_SYNCHRONIZED:
        case XR_SESSION_STATE_VISIBLE:
        case XR_SESSION_STATE_FOCUSED:
            arScene->setTrackingState(VROARTrackingState::Normal,
                                      VROARTrackingStateReason::None, false);
            break;
        default:
            arScene->setTrackingState(VROARTrackingState::Unavailable,
                                      VROARTrackingStateReason::None, false);
            break;
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Teardown
// ──────────────────────────────────────────────────────────────────────────────

void VROSceneRendererOpenXR::destroySwapchains() {
    int destroyed = 0;
    for (auto &sc : _swapchains) {
        if (sc.handle != XR_NULL_HANDLE) {
            xrDestroySwapchain(sc.handle);
            sc.handle = XR_NULL_HANDLE;
            --sLiveEyeSwapchains;
            ++destroyed;
        }
        sc.images.clear();
    }
    if (destroyed > 0) {
        ALOGI("OpenXR eye swapchains: live=%d (session destroyed %d)",
              sLiveEyeSwapchains.load(), destroyed);
    }
}

// Connects a Rive worker's frame callbacks to compositor invalidation and to
// the scene fallback. Read and written on the XR render thread alone; the
// worker's listener holds it weakly (VROOpenXRRiveFrameListener.h), so
// _riveLinks is its only owner.
struct __attribute__((visibility("hidden"))) VRORiveCompositorLink {
    std::weak_ptr<VROOpenXRRivePanelProducer> producer;
    VROOpenXRPanelCompositor *compositor = nullptr;
    std::string id;
    int widthPx = 0;
    int heightPx = 0;
    VROPanelCornerRadii radii;
    bool evicted = false;
    std::shared_ptr<VROOpenXRRivePanelFallback> fallback;
};

void VROSceneRendererOpenXR::destroySession() {
    _planeDetectionStatus.store(kPlaneDetectionTornDown);
    // Clear the runtime facts with it. They describe an XrInstance that no
    // longer exists, and getRuntimeInfo() has no other way to tell a caller
    // that what it is reading is from a torn-down session.
    _runtimeInfo = VROOpenXRRuntimeInfo{};
    // AR session teardown — destroy the plane detector before the XrSession.
    if (_arSession) {
        _arSession->destroyPlaneDetector();
        _arSession.reset();
    }

    // Passthrough teardown — must use loaded function pointers, not direct calls.
    if (_passthroughLayer != XR_NULL_HANDLE && _pfnDestroyPassthroughLayer) {
        _pfnDestroyPassthroughLayer(_passthroughLayer);
        _passthroughLayer = XR_NULL_HANDLE;
    }
    if (_passthrough != XR_NULL_HANDLE && _pfnDestroyPassthrough) {
        _pfnDestroyPassthrough(_passthrough);
        _passthrough = XR_NULL_HANDLE;
    }
    _panelCompositor.reset(); // destroy panel swapchains before xrDestroySession
    // Fallback textures first (GL deletion is queued on the driver); a
    // fallback the host still holds keeps its panel until the host drops it.
    for (auto &entry : _riveLinks) entry.second->fallback.reset();
    _riveLinks.clear();
    destroySwapchains();
    if (_appSpace != XR_NULL_HANDLE) {
        xrDestroySpace(_appSpace);
        _appSpace = XR_NULL_HANDLE;
    }
    if (_session != XR_NULL_HANDLE) {
        xrDestroySession(_session);
        _session = XR_NULL_HANDLE;
    }
}

void VROSceneRendererOpenXR::destroyEGLContext() {
    // Each panel's worker owns a context that shares _eglContext's objects on
    // _eglDisplay. dispose() returns once the worker has deleted its ring and
    // destroyed that context, which eglTerminate would otherwise pull out
    // from under it.
    for (const std::weak_ptr<VRORivePanel> &weak : _ringPanels) {
        if (std::shared_ptr<VRORivePanel> panel = weak.lock()) panel->dispose();
    }
    _ringPanels.clear();
    if (_eglDisplay != EGL_NO_DISPLAY) {
        eglMakeCurrent(_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (_eglSurface  != EGL_NO_SURFACE) eglDestroySurface(_eglDisplay, _eglSurface);
        if (_eglContext  != EGL_NO_CONTEXT) eglDestroyContext(_eglDisplay, _eglContext);
        eglTerminate(_eglDisplay);
    }
    _eglDisplay = EGL_NO_DISPLAY;
    _eglContext = EGL_NO_CONTEXT;
    _eglSurface = EGL_NO_SURFACE;
}

void VROSceneRendererOpenXR::destroyOpenXR() {
    if (_instance != XR_NULL_HANDLE) {
        xrDestroyInstance(_instance);
        _instance = XR_NULL_HANDLE;
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// VROSceneRenderer lifecycle
// ──────────────────────────────────────────────────────────────────────────────

void VROSceneRendererOpenXR::onStart() {
    ALOGV("onStart");
}

void VROSceneRendererOpenXR::onResume() {
    // Idempotent: must be safe to call multiple times. The Java side may end up
    // calling this from both onAttachedToWindow (manual catch-up for a missed
    // onResume) AND a later RN LifecycleEventListener.onHostResume firing.
    // std::thread::operator= terminates the process if the LHS is joinable, so
    // assigning a new thread on top of an already-running render thread aborts
    // the app. Re-entering when already running just clears the paused flag.
    if (_running) {
        ALOGV("onResume — already running, clearing paused flag");
        _paused = false;
        return;
    }
    ALOGV("onResume — starting render thread");
    _paused  = false;
    _running = true;
    _renderThread = std::thread(&VROSceneRendererOpenXR::renderLoop, this);
}

void VROSceneRendererOpenXR::onPause() {
    if (!_running || _paused) {
        ALOGV("onPause — already paused or not running, skipping");
        return;
    }
    ALOGV("onPause — pausing render thread");
    _paused = true;
    // The render loop checks _paused and idles; session state will transition
    // to VISIBLE or IDLE via xrPollEvent naturally.
}

void VROSceneRendererOpenXR::onStop() {
    ALOGV("onStop — stopping render thread");
    _running = false;
    if (_renderThread.joinable()) {
        _renderThread.join();
    }
}

namespace {
// Quaternion helpers on [x, y, z, w].
void quatMul(const float a[4], const float b[4], float out[4]) {
    float r[4] = {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
    memcpy(out, r, sizeof(r));
}
void quatRotate(const float q[4], const float v[3], float out[3]) {
    float p[4] = {v[0], v[1], v[2], 0}, qc[4] = {-q[0], -q[1], -q[2], q[3]}, t[4];
    quatMul(q, p, t);
    quatMul(t, qc, t);
    out[0] = t[0]; out[1] = t[1]; out[2] = t[2];
}
}  // namespace

bool VROSceneRendererOpenXR::passthroughBackgroundTransform(int64_t monotonicNs, const float lensRotation[4],
                                                            const float lensTranslation[3], const float K[4],
                                                            int width, int height, float outH[9]) {
    if (!_passthroughEnabled || width <= 0 || height <= 0 || K[0] <= 0 || K[1] <= 0) return false;
    XrFovf fov;
    float ipd;
    {
        std::lock_guard<std::mutex> lock(_eyeCacheMutex);
        if (!_eyeCacheValid) return false;
        fov = _leftEyeFov;
        ipd = _ipd;
    }
    float head[7];
    if (!locateHeadAtMonotonicNs(monotonicNs, head)) return false;

    // Camera in the world (GL axes): head * lens * 180° about X, as the recorder poses it.
    const float flip[4] = {1, 0, 0, 0};
    float camQ[4], camT[3];
    quatMul(head, lensRotation, camQ);
    quatMul(camQ, flip, camQ);
    quatRotate(head, lensTranslation, camT);
    for (int i = 0; i < 3; ++i) camT[i] += head[4 + i];
    float camQInv[4] = {-camQ[0], -camQ[1], -camQ[2], camQ[3]};

    // The left eye: half the eye distance to the head's left, looking where the head looks.
    const float eyeOffset[3] = {-ipd / 2, 0, 0};
    float eyeT[3];
    quatRotate(head, eyeOffset, eyeT);
    for (int i = 0; i < 3; ++i) eyeT[i] += head[4 + i];

    // Each corner of the recorded eye image, through a plane 2 m ahead, into the camera image.
    const float kPlaneDistance = 2.0f;
    const double ndc[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    double uv[4][2];
    for (int c = 0; c < 4; ++c) {
        float tx = std::tan(ndc[c][0] < 0 ? fov.angleLeft : fov.angleRight);
        float ty = std::tan(ndc[c][1] < 0 ? fov.angleDown : fov.angleUp);
        float pEye[3] = {tx * kPlaneDistance, ty * kPlaneDistance, -kPlaneDistance};
        float pWorld[3];
        quatRotate(head, pEye, pWorld);
        for (int i = 0; i < 3; ++i) pWorld[i] += eyeT[i];
        float rel[3] = {pWorld[0] - camT[0], pWorld[1] - camT[1], pWorld[2] - camT[2]};
        float pCam[3];
        quatRotate(camQInv, rel, pCam);
        // GL camera axes to optical: Y and Z negated.
        float x = pCam[0], y = -pCam[1], z = -pCam[2];
        if (z <= 0.01f) return false;
        uv[c][0] = (K[0] * x / z + K[2]) / width;
        uv[c][1] = (K[1] * y / z + K[3]) / height;
    }

    // The homography taking the four NDC corners to their camera UVs (h33 = 1).
    double A[8][9];
    for (int c = 0; c < 4; ++c) {
        double x = ndc[c][0], y = ndc[c][1], u = uv[c][0], v = uv[c][1];
        double r1[9] = {x, y, 1, 0, 0, 0, -u * x, -u * y, u};
        double r2[9] = {0, 0, 0, x, y, 1, -v * x, -v * y, v};
        memcpy(A[2 * c], r1, sizeof(r1));
        memcpy(A[2 * c + 1], r2, sizeof(r2));
    }
    for (int col = 0; col < 8; ++col) {
        int piv = col;
        for (int r = col + 1; r < 8; ++r) if (std::fabs(A[r][col]) > std::fabs(A[piv][col])) piv = r;
        if (std::fabs(A[piv][col]) < 1e-12) return false;
        if (piv != col) for (int k = 0; k < 9; ++k) std::swap(A[col][k], A[piv][k]);
        for (int r = 0; r < 8; ++r) {
            if (r == col) continue;
            double f = A[r][col] / A[col][col];
            for (int k = col; k < 9; ++k) A[r][k] -= f * A[col][k];
        }
    }
    for (int i = 0; i < 8; ++i) outH[i] = (float) (A[i][8] / A[i][i]);
    outH[8] = 1;
    return true;
}

bool VROSceneRendererOpenXR::locateHeadAtMonotonicNs(int64_t monotonicNs, float out[7]) {
    if (!_xrConvertTimespecTimeToTime || _session == XR_NULL_HANDLE || _appSpace == XR_NULL_HANDLE) {
        return false;
    }
    if (_headSpace == XR_NULL_HANDLE) {
        XrReferenceSpaceCreateInfo refInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
        refInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        refInfo.poseInReferenceSpace = { {0, 0, 0, 1}, {0, 0, 0} };
        if (XR_FAILED(xrCreateReferenceSpace(_session, &refInfo, &_headSpace))) {
            _headSpace = XR_NULL_HANDLE;
            return false;
        }
    }
    struct timespec ts;
    ts.tv_sec  = (time_t)(monotonicNs / 1000000000LL);
    ts.tv_nsec = (long)(monotonicNs % 1000000000LL);
    XrTime xrTime = 0;
    if (XR_FAILED(_xrConvertTimespecTimeToTime(_instance, &ts, &xrTime))) {
        return false;
    }
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(xrLocateSpace(_headSpace, _appSpace, xrTime, &loc))) {
        return false;
    }
    const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((loc.locationFlags & valid) != valid) {
        return false;
    }
    out[0] = loc.pose.orientation.x; out[1] = loc.pose.orientation.y;
    out[2] = loc.pose.orientation.z; out[3] = loc.pose.orientation.w;
    out[4] = loc.pose.position.x;    out[5] = loc.pose.position.y;    out[6] = loc.pose.position.z;
    return true;
}

void VROSceneRendererOpenXR::onDestroy() {
    if (_arSession) {
        _arSession->setHeadLocator(nullptr);
    }
    if (_headSpace != XR_NULL_HANDLE) {
        xrDestroySpace(_headSpace);
        _headSpace = XR_NULL_HANDLE;
    }
    onStop();
    if (_handUpdate) {
        _handUpdate->detach();  // before _jview is deleted below
    }
    if (_inputController) {
        _inputController->destroyHandTrackers();
        _inputController->destroySpaces();
        _inputController->destroyRenderModels();  // waits out a background xrLoadRenderModelFB
        _inputController->destroyActionSet();
    }
    destroySession();
    destroyEGLContext();
    destroyOpenXR();

    // Release global refs after the render thread is fully stopped.
    //
    // onDestroy is invoked from `Java_com_viro_core_Renderer_nativeDestroyRenderer`,
    // i.e. the JVM main thread already attached by the JNI bridge. Calling
    // DetachCurrentThread on a thread that's mid-JNI-call aborts ART with
    // "attempting to detach while still running code" (SIGABRT). Use GetEnv
    // to detect attached state and only Attach/Detach if we were actually
    // running on a non-attached thread.
    if (_jvm && _jview) {
        JNIEnv *env       = nullptr;
        bool    attached  = false;
        jint    res       = _jvm->GetEnv((void **) &env, JNI_VERSION_1_6);
        if (res == JNI_EDETACHED) {
            if (_jvm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                attached = true;
            } else {
                env = nullptr;
            }
        }
        if (env) {
            env->DeleteGlobalRef(_jview);
            env->DeleteGlobalRef(_activity);
        }
        if (attached) {
            _jvm->DetachCurrentThread();
        }
        _jview    = nullptr;
        _activity = nullptr;
    }
    ALOGV("VROSceneRendererOpenXR destroyed");
}

VROOpenXRPanelError VROSceneRendererOpenXR::addCompositorPanel(
    const VROOpenXRPanelDesc &desc, VROOpenXRPanelProducer producer) {
    if (!_panelCompositor) return VROOpenXRPanelError::SessionUnavailable;
    return _panelCompositor->addPanel(desc, std::move(producer));
}

bool VROSceneRendererOpenXR::setCompositorPanelVisible(
    const std::string &id, bool visible) {
    return _panelCompositor && _panelCompositor->setPanelVisible(id, visible);
}

bool VROSceneRendererOpenXR::updateCompositorPanelPose(
    const std::string &id, const XrPosef &pose) {
    return _panelCompositor && _panelCompositor->updatePanelPose(id, pose);
}

bool VROSceneRendererOpenXR::invalidateCompositorPanelContent(const std::string &id) {
    return _panelCompositor && _panelCompositor->invalidatePanelContent(id);
}

bool VROSceneRendererOpenXR::removeCompositorPanel(const std::string &id) {
    if (!_panelCompositor || !_panelCompositor->removePanel(id)) return false;
    // After the swapchain and the finish pass are gone. The fallback texture
    // keeps its own reference to the Rive panel until the host drops its
    // handle (a PersistentRef with its own shared_ptr).
    auto link = _riveLinks.find(id);
    if (link != _riveLinks.end()) {
        link->second->fallback.reset();
        _riveLinks.erase(link);
    }
    _layerLimitCap = 0;
    return true;
}

void VROSceneRendererOpenXR::setCompositorPanelPresentationListener(
    VROOpenXRPanelPresentationListener listener) {
    _hostPresentationListener =
        listener ? std::make_shared<VROOpenXRPanelPresentationListener>(std::move(listener))
                 : nullptr;
}

VROOpenXRPanelPresentation VROSceneRendererOpenXR::getCompositorPanelPresentation(
    const std::string &id) const {
    return _panelCompositor ? _panelCompositor->presentation(id)
                            : VROOpenXRPanelPresentation::Pending;
}

std::shared_ptr<VROTexture> VROSceneRendererOpenXR::getRiveCompositorPanelFallbackTexture(
    const std::string &id) const {
    auto it = _riveLinks.find(id);
    return it == _riveLinks.end() ? nullptr : it->second->fallback;
}

VROOpenXRCompositorPanelCapabilities
VROSceneRendererOpenXR::getCompositorPanelCapabilities() const {
    VROOpenXRCompositorPanelCapabilities capabilities;
    if (!_panelCompositor) return capabilities;
    capabilities.sessionReady = true;
    capabilities.cylinder = _panelCompositor->supportsCylinder();
    capabilities.maxPanels = _panelCompositor->maxPanels();
    capabilities.rive = VRORivePanel::isAvailable() && _eglContext != EGL_NO_CONTEXT;
    return capabilities;
}

// Inside appendLayers, before xrEndFrame: must not touch the compositor's
// panel list. GL work on this context is fine (the finish pass does it here).
void VROSceneRendererOpenXR::onCompositorPanelPresentation(
    const std::string &id, VROOpenXRPanelPresentation presentation,
    VROOpenXRPanelEvictionReason reason) {
    ALOGI("compositor panel %s: %s (%s)", id.c_str(),
          VROOpenXRPanelPresentationName(presentation), VROOpenXRPanelEvictionReasonName(reason));
    auto it = _riveLinks.find(id);
    if (it != _riveLinks.end()) {
        VRORiveCompositorLink &link = *it->second;
        link.evicted = presentation == VROOpenXRPanelPresentation::Evicted;
        std::shared_ptr<VROOpenXRRivePanelProducer> producer = link.producer.lock();
        if (link.evicted && !link.fallback && producer && _openxrDriver) {
            auto fallback = std::make_shared<VROOpenXRRivePanelFallback>(
                producer->panel(), link.widthPx, link.heightPx, link.radii);
            if (fallback->init(_openxrDriver)) {
                link.fallback = fallback;
            } else {
                ALOGE("compositor panel %s: scene fallback texture could not be built", id.c_str());
            }
        }
        // Show the current frame at once; later frames update it while evicted.
        if (link.evicted && link.fallback) link.fallback->update();
    }
    // The host hears about it at the start of the next frame, where it may
    // change panels and the scene graph freely.
    std::weak_ptr<VROOpenXRPanelPresentationListener> host = _hostPresentationListener;
    if (host.expired()) return;
    VROPlatformDispatchAsyncRenderer([host, id, presentation, reason] {
        if (std::shared_ptr<VROOpenXRPanelPresentationListener> listener = host.lock()) {
            (*listener)(id, presentation, reason);
        }
    });
}

VROOpenXRPanelError VROSceneRendererOpenXR::addRiveCompositorPanel(
    const VROOpenXRPanelDesc &desc, float cornerRadiusMeters, VRORivePanelOptions options,
    VRORivePanel::StatusListener listener, std::shared_ptr<VRORivePanel> *outPanel) {
    if (!_panelCompositor || _eglContext == EGL_NO_CONTEXT) {
        return VROOpenXRPanelError::SessionUnavailable;
    }
    if (outPanel == nullptr) return VROOpenXRPanelError::MissingProducer;
    if (!VRORivePanel::isAvailable()) return VROOpenXRPanelError::ProducerUnavailable;
    // Before the Rive worker, its EGL context and a ring of up to three
    // 4096x4096 textures exist: addPanel would refuse the same desc after
    // all of that was built.
    const VROOpenXRPanelError invalid = _panelCompositor->validatePanel(desc);
    if (invalid != VROOpenXRPanelError::None) return invalid;
    if (!std::isfinite(cornerRadiusMeters) || cornerRadiusMeters < 0.0f) {
        return VROOpenXRPanelError::InvalidDimensions;
    }

    // The consumer rounds; Rive draws square (ADR 0001 "Corner ownership").
    const VROPanelCornerRadii radii = VROPanelCornerRadiiPx(
        cornerRadiusMeters, desc.widthMeters, desc.heightMeters,
        (float) desc.widthPixels, (float) desc.heightPixels);
    options.cornerRadiusPx = 0.0f;
    options.coverageRadiusXPx = radii.x;
    options.coverageRadiusYPx = radii.y;

    auto link = std::make_shared<VRORiveCompositorLink>();
    link->compositor = _panelCompositor.get();
    link->id = desc.id;
    link->widthPx = (int) desc.widthPixels;
    link->heightPx = (int) desc.heightPixels;
    link->radii = radii;
    // Worker thread: at most one invalidation in flight per panel. The task
    // runs on this thread from VROPlatformDrainRendererQueue (direct queue,
    // enabled for OpenXR). A live producer means its compositor panel, and so
    // the compositor, still exists: the compositor owns the only reference.
    // The link is captured weakly: the fallback it owns holds the panel, and
    // the panel holds this listener.
    auto onFrame = VROMakeRiveFrameListener(
        std::weak_ptr<VRORiveCompositorLink>(link),
        [](std::function<void()> task) { VROPlatformDispatchAsyncRenderer(std::move(task)); },
        [](VRORiveCompositorLink &live) {
            if (!live.producer.lock()) return;
            live.compositor->invalidatePanelContent(live.id);
            // While evicted the compositor does not call the producer, so the
            // fallback is the only copy that tracks the animation.
            if (live.evicted && live.fallback) live.fallback->update();
        });

    std::shared_ptr<VRORivePanel> panel = VRORivePanel::createTextureRing(
        _eglDisplay, _eglContext, (int) desc.widthPixels, (int) desc.heightPixels, options,
        std::move(listener), onFrame);
    if (!panel) return VROOpenXRPanelError::ProducerUnavailable;
    _ringPanels.erase(std::remove_if(_ringPanels.begin(), _ringPanels.end(),
                                     [](const std::weak_ptr<VRORivePanel> &weak) {
                                         return weak.expired();
                                     }),
                      _ringPanels.end());
    _ringPanels.push_back(panel);

    std::string error;
    std::shared_ptr<VROOpenXRRivePanelProducer> producer =
        VROOpenXRRivePanelProducer::create(panel, _panelSwapchainFormat, radii, &error);
    if (!producer) {
        ALOGE("addRiveCompositorPanel(%s): %s", desc.id.c_str(), error.c_str());
        panel->dispose();
        return VROOpenXRPanelError::ProducerUnavailable;
    }
    link->producer = producer;
    VROOpenXRPanelError result =
        _panelCompositor->addPanel(desc, VROOpenXRRivePanelProducer::bind(producer));
    if (result != VROOpenXRPanelError::None) {
        producer.reset();  // finish-pass GL objects, on this thread
        panel->dispose();
        return result;
    }
    _riveLinks[desc.id] = link;
    *outPanel = std::move(panel);
    return VROOpenXRPanelError::None;
}

void VROSceneRendererOpenXR::onTouchEvent(int /*action*/, float /*x*/, float /*y*/) {
    // Quest has no touchscreen — controller events handled in input controller
}

void VROSceneRendererOpenXR::onKeyEvent(int /*keyCode*/, int /*action*/) {}

void VROSceneRendererOpenXR::recenterTracking() {
    _recenterRequested = true;
}

void VROSceneRendererOpenXR::requestSpaceSetup(
        std::function<void(int status, int xrResult)> callback) {
    if (!callback) return;
    if (!_arSession || _session == XR_NULL_HANDLE) {
        ALOGW("requestSpaceSetup: unsupported (no room-model session on this runtime)");
        callback((int)VROARSessionOpenXR::SceneCaptureStatus::Unsupported, 0);
        return;
    }
    _arSession->requestSceneCapture(
        [callback](VROARSessionOpenXR::SceneCaptureStatus status, int xrResult) {
            callback((int)status, xrResult);
        });
}

XrSpace VROSceneRendererOpenXR::applyRecenter(XrTime time) {
    // The head is located in a fresh space of the app space's type (LOCAL or
    // LOCAL_FLOOR), which the new space's pose is relative to, not in _appSpace,
    // which an earlier recentre moved away from it.
    XrReferenceSpaceCreateInfo refInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    refInfo.poseInReferenceSpace = { {0, 0, 0, 1}, {0, 0, 0} };
    XrSpace viewSpace  = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    refInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    bool created = XR_SUCCEEDED(xrCreateReferenceSpace(_session, &refInfo, &viewSpace));
    refInfo.referenceSpaceType = _appSpaceType;
    created = created && XR_SUCCEEDED(xrCreateReferenceSpace(_session, &refInfo, &localSpace));

    XrSpaceLocation headLoc = { XR_TYPE_SPACE_LOCATION };
    if (created) {
        xrLocateSpace(viewSpace, localSpace, time, &headLoc);
    }
    if (viewSpace != XR_NULL_HANDLE)  xrDestroySpace(viewSpace);
    if (localSpace != XR_NULL_HANDLE) xrDestroySpace(localSpace);
    if (!created) {
        ALOGE("recenterTracking: failed to create the VIEW or LOCAL space");
        return XR_NULL_HANDLE;
    }
    if (!(headLoc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        ALOGW("recenterTracking: head orientation not valid — skipped");
        return XR_NULL_HANDLE;
    }

    // Extract yaw from head orientation (keep scene upright — Y-axis rotation only).
    XrQuaternionf &q = headLoc.pose.orientation;
    float yaw = atan2f(2.0f * (q.w * q.y + q.x * q.z),
                       1.0f - 2.0f * (q.y * q.y + q.z * q.z));

    // Rebuild the same origin type at the current head XZ and yaw. The vertical
    // origin is preserved per mode: eye-level keeps y=0; native LOCAL_FLOOR
    // keeps the floor at y=0; the emulated floor re-derives the STAGE offset now
    // (the user may have moved to a different floor height).
    XrReferenceSpaceCreateInfo spaceInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    spaceInfo.referenceSpaceType = _appSpaceType;
    float originY = 0.0f;
    if (_appSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL &&
        _trackingOrigin == VROTrackingOrigin::Floor) {
        float offsetY = 0.0f;
        if (deriveFloorOffset(time, &offsetY)) {
            _floorOffsetY = offsetY;
        }
        // Negative for the same reason as buildReferenceSpace: _floorOffsetY is the
        // floor's depth BELOW the LOCAL origin, and this is the new origin's pose.
        originY = -_floorOffsetY;  // keep the last good offset if this probe missed
    }
    spaceInfo.poseInReferenceSpace.position    = { headLoc.pose.position.x,
                                                    originY,
                                                    headLoc.pose.position.z };
    spaceInfo.poseInReferenceSpace.orientation = { 0.0f,
                                                    sinf(yaw * 0.5f),
                                                    0.0f,
                                                    cosf(yaw * 0.5f) };

    XrSpace newSpace = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateReferenceSpace(_session, &spaceInfo, &newSpace))) {
        ALOGE("recenterTracking: xrCreateReferenceSpace failed");
        return XR_NULL_HANDLE;
    }

    // The base space stays put, so a point fixed in the room keeps its base
    // coordinates and its scene coordinates move, as after a system recentre.
    VROMatrix4f move = xrPoseToMatrix(spaceInfo.poseInReferenceSpace).invert()
        .multiply(xrPoseToMatrix(_spaceOffset));
    _roomMoveAt      = _roomMovePending ? std::max(_roomMoveAt, time) : time;
    _roomMove        = _roomMovePending ? move.multiply(_roomMove) : move;
    _roomMovePending = true;

    XrSpace oldSpace = installAppSpace(newSpace, _appSpaceType, spaceInfo.poseInReferenceSpace);
    ALOGV("recenterTracking: recentered (yaw=%.2f rad, originY=%.3f)", yaw, originY);
    return oldSpace;
}

// ──────────────────────────────────────────────────────────────────────────────
// Render thread
// ──────────────────────────────────────────────────────────────────────────────

void VROSceneRendererOpenXR::renderLoop() {
    prctl(PR_SET_NAME, "VROOpenXRRender", 0, 0, 0);
    ALOGV("Render thread started");

    // Make the EGL context current on this thread (main thread released it in constructor)
    EGLBoolean eglOk = eglMakeCurrent(_eglDisplay, _eglSurface, _eglSurface, _eglContext);
    if (!eglOk) {
        ALOGE("eglMakeCurrent failed on render thread: 0x%x", eglGetError());
        return;
    }
    ALOGV("EGL context current on render thread");

    // Mark this thread as the Viro renderer thread so passert_thread() checks pass.
    VROThreadRestricted::setThread(VROThreadName::Renderer);

    // Attach to JVM so we can call back into Java each frame (drains mRenderQueue /
    // FrameListeners registered by the user from the React Native side).
    JNIEnv *env = nullptr;
    _jvm->AttachCurrentThread(&env, nullptr);
    jclass   viewCls       = env->GetObjectClass(_jview);
    jmethodID onDrawFrameM = env->GetMethodID(viewCls, "onDrawFrame", "()V");
    env->DeleteLocalRef(viewCls);

    while (_running) {
        pollEvents();

        if (_paused || _sessionState == XR_SESSION_STATE_IDLE ||
                       _sessionState == XR_SESSION_STATE_UNKNOWN) {
            usleep(100000);  // 100ms — don't burn CPU when idle/paused
            continue;
        }

        // OpenXR spec: the frame loop (xrWaitFrame/xrBeginFrame/xrEndFrame) must run
        // as soon as the session is running (_sessionRunning=true, set in READY handler
        // when xrBeginSession succeeds). The runtime only transitions from READY →
        // SYNCHRONIZED after it sees the first completed frame loop iteration.
        if (_sessionRunning) {
            renderFrame();

            // Drive Java FrameListeners / PlatformUtil render-thread callbacks
            // only when the app has visible content (VISIBLE or FOCUSED states).
            if (_sessionState == XR_SESSION_STATE_VISIBLE ||
                _sessionState == XR_SESSION_STATE_FOCUSED) {
                env->CallVoidMethod(_jview, onDrawFrameM);
            }
        }
    }

    // The hand occlusion GL objects belong to this context; free them while
    // it is still current. They are recreated if the render thread restarts.
    if (_handOcclusion) {
        _handOcclusion->destroyGL();
    }

    // onDestroy tears resources down after joining this thread, when the GL
    // context is no longer current. Complete panel work before releasing it.
    if (_panelCompositor) _panelCompositor->finishPendingGpuWork();
    releaseHandJointsArray(env);
    releaseSpatialStylusArray(env);
    _jvm->DetachCurrentThread();
    eglMakeCurrent(_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    ALOGV("Render thread exited");
}

void VROSceneRendererOpenXR::pollEvents() {
    XrEventDataBuffer event = { XR_TYPE_EVENT_DATA_BUFFER };
    while (xrPollEvent(_instance, &event) == XR_SUCCESS) {
        switch (event.type) {
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                auto *stateEvent =
                    reinterpret_cast<XrEventDataSessionStateChanged *>(&event);
                handleSessionStateChange(stateEvent);
                break;
            }
            case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
                // The runtime is recentering a reference space (the user
                // long-pressed Home on PICO / held the Oculus button). When it is
                // the app space's type, the pose content was located against is
                // about to move, so rebuild the app space to match; otherwise the
                // world stays pinned to the pre-recenter origin and drifts off
                // from the user.
                auto *change =
                    reinterpret_cast<XrEventDataReferenceSpaceChangePending *>(&event);
                ALOGV("Reference space change pending (type %d, pose valid %d)",
                      (int)change->referenceSpaceType, (int)change->poseValid);
                if (change->referenceSpaceType == _appSpaceType &&
                    _session != XR_NULL_HANDLE) {
                    if (_arSession) {
                        _arSession->onBaseSpaceChangePending(change->changeTime);
                    }
                    XrPosef oldOffset = _spaceOffset;
                    XrSpace rebuilt = XR_NULL_HANDLE;
                    XrReferenceSpaceType rebuiltType = _appSpaceType;
                    XrPosef rebuiltPose = _spaceOffset;
                    if (buildReferenceSpace(_trackingOrigin, &rebuilt, &rebuiltType,
                                            &rebuiltPose)) {
                        XrSpace old = installAppSpace(rebuilt, rebuiltType, rebuiltPose);
                        if (old != XR_NULL_HANDLE) xrDestroySpace(old);
                        ALOGI("Reference space rebuilt after runtime recenter");
                    }
                    if (change->poseValid) {
                        // poseInPreviousSpace is the new base origin in the old one.
                        // The app space sat at oldOffset in the old base and sits at
                        // _spaceOffset in the new one.
                        VROMatrix4f move = xrPoseToMatrix(_spaceOffset).invert()
                            .multiply(xrPoseToMatrix(change->poseInPreviousSpace).invert())
                            .multiply(xrPoseToMatrix(oldOffset));
                        _roomMove        = _roomMovePending ? move.multiply(_roomMove) : move;
                        _roomMoveAt      = change->changeTime;
                        _roomMovePending = true;
                    }
                }
                break;
            }
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                ALOGE("Instance loss pending — shutting down");
                _running = false;
                break;
            case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:
                // A controller pick-up / put-down (or hand-tracking handoff)
                // rebinds the active profile. Re-log so [XR-DIAG] reflects it.
                if (_inputController) {
                    _inputController->logActiveInteractionProfiles(_session);
                }
                break;
            case XR_TYPE_EVENT_DATA_BOUNDARY_VISIBILITY_CHANGED_META: {
                auto *boundaryEvent =
                    reinterpret_cast<XrEventDataBoundaryVisibilityChangedMETA *>(&event);
                _boundaryVisibility = boundaryEvent->boundaryVisibility;
                ALOGV("Boundary visibility changed: %d", (int)_boundaryVisibility);
                break;
            }
            case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
                auto *rateEvent =
                    reinterpret_cast<XrEventDataDisplayRefreshRateChangedFB *>(&event);
                ALOGI("[XR-QUALITY] display refresh rate changed: %.2f Hz -> %.2f Hz",
                      rateEvent->fromDisplayRefreshRate, rateEvent->toDisplayRefreshRate);
                break;
            }
            case XR_TYPE_EVENT_DATA_SPACE_QUERY_RESULTS_AVAILABLE_FB:
            case XR_TYPE_EVENT_DATA_SPACE_QUERY_COMPLETE_FB:
            case XR_TYPE_EVENT_DATA_SPACE_SET_STATUS_COMPLETE_FB:
            // CL-H. Every spatial-entity call is asynchronous and answers through
            // an event here, so an event this switch does not forward is a call
            // that never completes — no error, no timeout, just a callback that
            // is never invoked. These two were falling into `default` while
            // onSpatialEvent had handlers waiting for them, which is why
            // xrCreateSpatialAnchorFB succeeded on device and co-location still
            // hung: the anchor existed and nothing was told about it.
            case XR_TYPE_EVENT_DATA_SPATIAL_ANCHOR_CREATE_COMPLETE_FB:
            case XR_TYPE_EVENT_DATA_SHARE_SPACES_COMPLETE_META:
            // requestSpaceSetup() waits on this one; not forwarded, its promise
            // would never settle.
            case XR_TYPE_EVENT_DATA_SCENE_CAPTURE_COMPLETE_FB:
                // XR_FB_scene room-entity query + component-enable events, the
                // anchor create / share completions co-location waits on, and
                // the Space Setup completion.
                if (_arSession) {
                    _arSession->onSpatialEvent(event);
                }
                break;
            default:
                break;
        }
        event = { XR_TYPE_EVENT_DATA_BUFFER };
    }
}

void VROSceneRendererOpenXR::handleSessionStateChange(
        XrEventDataSessionStateChanged *event) {

    _sessionState = event->state;
    ALOGV("Session state → %d", (int)_sessionState);
    pushARTrackingState();

    // The first focus is the scene starting, so only later changes are reported.
    bool focused = _sessionState == XR_SESSION_STATE_FOCUSED;
    if (focused != _inputFocused) {
        _inputFocused = focused;
        if (_hasBeenFocused) {
            notifyInputFocus(focused);
        }
        _hasBeenFocused = _hasBeenFocused || focused;
    }

    switch (_sessionState) {
        case XR_SESSION_STATE_READY: {
            XrSessionBeginInfo beginInfo = { XR_TYPE_SESSION_BEGIN_INFO };
            beginInfo.primaryViewConfigurationType =
                XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            const XrResult beginResult = xrBeginSession(_session, &beginInfo);
            if (XR_FAILED(beginResult)) {
                ALOGE("OpenXR call failed at %s:%d  result=%d  expr: %s",
                      __FILE__, __LINE__, (int)beginResult, "xrBeginSession");
            }
            _sessionRunning = true;
            resetFloorDiagnostic();   // a resumed session re-settles its tracking
            ALOGV("Session began");
            // The runtime may reset the rate across a pause, so the request is
            // repeated on every begin, not only the first.
            if (XR_SUCCEEDED(beginResult)) {
                applyDisplayRefreshRate();
            }
            break;
        }
        case XR_SESSION_STATE_FOCUSED:
            // The runtime binds an interaction profile only once the app is
            // focused. Log the active profiles the first time we reach FOCUSED;
            // XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED handles rebinds.
            if (!_loggedFocusProfiles && _inputController) {
                _inputController->logActiveInteractionProfiles(_session);
                _loggedFocusProfiles = true;
            }
            break;
        case XR_SESSION_STATE_STOPPING:
            XR_CHECK(xrEndSession(_session));
            _sessionRunning = false;
            ALOGV("Session ended");
            break;
        case XR_SESSION_STATE_LOSS_PENDING:
        case XR_SESSION_STATE_EXITING:
            _running = false;
            break;
        default:
            break;
    }
}

void VROSceneRendererOpenXR::notifyInputFocus(bool focused) {
    JNIEnv *env = nullptr;
    bool attached = false;
    if (_jvm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        _jvm->AttachCurrentThread(&env, nullptr);
        attached = true;
    }
    if (env) {
        jclass cls = env->GetObjectClass(_jview);
        jmethodID mid = env->GetMethodID(cls, "onNativeInputFocusChanged", "(Z)V");
        env->DeleteLocalRef(cls);
        if (mid) env->CallVoidMethod(_jview, mid, (jboolean)focused);
    }
    if (attached) _jvm->DetachCurrentThread();
}

void VROSceneRendererOpenXR::notifyRoomMoved(const VROMatrix4f &move) {
    JNIEnv *env = nullptr;
    bool attached = false;
    if (_jvm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        _jvm->AttachCurrentThread(&env, nullptr);
        attached = true;
    }
    if (env) {
        jclass cls = env->GetObjectClass(_jview);
        jmethodID mid = env->GetMethodID(cls, "onNativeRoomMoved", "([F)V");
        env->DeleteLocalRef(cls);
        jfloatArray array = env->NewFloatArray(16);
        if (mid && array) {
            env->SetFloatArrayRegion(array, 0, 16, move.getArray());
            env->CallVoidMethod(_jview, mid, array);
        }
        if (array) env->DeleteLocalRef(array);
    }
    if (attached) _jvm->DetachCurrentThread();
}

// Called once per rendered frame, after input, on the render thread, which the
// render loop attached to the JVM. The joints are located at the frame's
// predicted display time in _appSpace, the space the views and the scene use,
// so a joint position is a scene (world) position.
void VROSceneRendererOpenXR::reportHandJoints(XrTime time) {
    if (!_handJointsEnabled || !_inputController || !_inputController->isHandTrackingEnabled()) {
        _handJoints.reset();
        return;
    }
    if (!_handJoints.update(_appSpace, time)) {
        return;
    }
    JNIEnv *env = nullptr;
    if (_jvm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
        return;
    }
    if (_handJointsArray == nullptr) {
        jfloatArray local = env->NewFloatArray(VROHandJointsOpenXR::kFloatCount);
        if (local == nullptr) {
            env->ExceptionClear();
            return;
        }
        _handJointsArray = (jfloatArray)env->NewGlobalRef(local);
        env->DeleteLocalRef(local);
        jclass cls = env->GetObjectClass(_jview);
        _onHandJointsMethod = env->GetMethodID(cls, "onNativeHandJoints", "([F)V");
        env->DeleteLocalRef(cls);
        if (_onHandJointsMethod == nullptr) {
            env->ExceptionClear();
        }
    }
    if (_onHandJointsMethod == nullptr) {
        return;
    }
    env->SetFloatArrayRegion(_handJointsArray, 0, VROHandJointsOpenXR::kFloatCount,
                             _handJoints.data());
    env->CallVoidMethod(_jview, _onHandJointsMethod, _handJointsArray);
    if (env->ExceptionCheck()) {
        // A throwing listener must not take the render thread down with it.
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
}

void VROSceneRendererOpenXR::reportSpatialStylus(XrTime time) {
    if (!_spatialStylusEnabled || !_inputController) {
        _lastSpatialStylusActive = false;
        return;
    }
    const VROSpatialStylusSample &sample = _inputController->getSpatialStylusSample();
    if (!sample.active && !_lastSpatialStylusActive) return;

    JNIEnv *env = nullptr;
    if (_jvm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK || env == nullptr) return;
    constexpr jsize kFloatCount = 34;
    if (_spatialStylusArray == nullptr) {
        jfloatArray local = env->NewFloatArray(kFloatCount);
        if (local == nullptr) { env->ExceptionClear(); return; }
        _spatialStylusArray = (jfloatArray)env->NewGlobalRef(local);
        env->DeleteLocalRef(local);
        jclass cls = env->GetObjectClass(_jview);
        _onSpatialStylusMethod = env->GetMethodID(cls, "onNativeSpatialStylus", "([F)V");
        env->DeleteLocalRef(cls);
        if (_onSpatialStylusMethod == nullptr) env->ExceptionClear();
    }
    if (_onSpatialStylusMethod == nullptr) return;

    jfloat values[kFloatCount] = {};
    values[0] = sample.active ? 1.0f : 0.0f;
    values[1] = sample.tracked ? 1.0f : 0.0f;
    values[2] = static_cast<float>(sample.hand);
    values[3] = sample.tipPressure;
    values[4] = sample.middlePressure;
    values[5] = sample.frontPressed ? 1.0f : 0.0f;
    values[6] = sample.frontDoubleTap ? 1.0f : 0.0f;
    values[7] = sample.backPressed ? 1.0f : 0.0f;
    values[8] = sample.backDoubleTap ? 1.0f : 0.0f;
    values[9] = sample.systemPressed ? 1.0f : 0.0f;
    values[10] = sample.docked ? 1.0f : 0.0f;
    for (int i = 0; i < 3; ++i) values[11 + i] = sample.tipPosition[i];
    for (int i = 0; i < 4; ++i) values[14 + i] = sample.tipOrientation[i];
    for (int i = 0; i < 3; ++i) values[18 + i] = sample.aimPosition[i];
    for (int i = 0; i < 4; ++i) values[21 + i] = sample.aimOrientation[i];
    for (int i = 0; i < 3; ++i) values[25 + i] = sample.gripPosition[i];
    for (int i = 0; i < 4; ++i) values[28 + i] = sample.gripOrientation[i];
    // A float holds a day of milliseconds only to 8 ms, too coarse to tell two
    // frames apart, so the seconds and the milliseconds within them go apart.
    values[32] = static_cast<float>(sample.time / 1000000000);
    values[33] = static_cast<float>(sample.time % 1000000000) / 1000000.0f;

    env->SetFloatArrayRegion(_spatialStylusArray, 0, kFloatCount, values);
    env->CallVoidMethod(_jview, _onSpatialStylusMethod, _spatialStylusArray);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    _lastSpatialStylusActive = sample.active;
}

void VROSceneRendererOpenXR::releaseSpatialStylusArray(JNIEnv *env) {
    if (env && _spatialStylusArray) env->DeleteGlobalRef(_spatialStylusArray);
    _spatialStylusArray = nullptr;
    _onSpatialStylusMethod = nullptr;
    _lastSpatialStylusActive = false;
}

void VROSceneRendererOpenXR::releaseHandJointsArray(JNIEnv *env) {
    if (env && _handJointsArray) {
        env->DeleteGlobalRef(_handJointsArray);
    }
    _handJointsArray    = nullptr;
    _onHandJointsMethod = nullptr;
    _handJoints.reset();
}

// ──────────────────────────────────────────────────────────────────────────────
// Frame render
// ──────────────────────────────────────────────────────────────────────────────

// Tracked, renderable frames to let the runtime settle before sampling the floor
// diagnostic (~0.3 s at 90 Hz). Sampled once, off the first frames: xrLocateViews
// can report a valid-but-inferred pose at the origin while the session is only
// SYNCHRONIZED, and the runtime may not have published its stage bounds yet —
// either reads as "eye Y ~0", the exact value the log is meant to distinguish.
static constexpr int kFloorDiagSettleFrames = 30;

void VROSceneRendererOpenXR::renderFrame() {
    // Drain pending renderer tasks (setSceneController, texture uploads, etc.)
    // submitted via VROPlatformDispatchAsyncRenderer from any thread.
    VROPlatformDrainRendererQueue();

    // ── Wait for the display ──────────────────────────────────────────────────
    XrFrameWaitInfo waitInfo  = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState    frameState= { XR_TYPE_FRAME_STATE };
    XR_CHECK(xrWaitFrame(_session, &waitInfo, &frameState));
    _lastPredictedDisplayTime = frameState.predictedDisplayTime;

    // Applied here, before anything this frame uses _appSpace
    XrSpace retiredSpace = _recenterRequested.exchange(false)
        ? applyRecenter(frameState.predictedDisplayTime)
        : XR_NULL_HANDLE;

    if (_roomMovePending && frameState.predictedDisplayTime >= _roomMoveAt) {
        _roomMovePending = false;
        notifyRoomMoved(_roomMove);
    }

    // Deferred floor origin. buildReferenceSpace needs a locatable STAGE, which PICO
    // withholds until a few frames in, so createReferenceSpace() at session start
    // fell to eye-level and set _floorOriginPending. Now that we have a valid
    // predicted display time, retry; buildReferenceSpace clears the flag the frame
    // it lands a real floor. Cheap and self-terminating — a few OpenXR calls, gated
    // on the flag, and it stops the moment the floor takes.
    if (_floorOriginPending && _trackingOrigin == VROTrackingOrigin::Floor) {
        XrSpace rebuilt = XR_NULL_HANDLE;
        XrReferenceSpaceType rebuiltType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        XrPosef rebuiltPose = { {0, 0, 0, 1}, {0, 0, 0} };
        bool ok = buildReferenceSpace(VROTrackingOrigin::Floor, &rebuilt, &rebuiltType,
                                      &rebuiltPose);
        if (ok && !_floorOriginPending) {
            XrSpace old = installAppSpace(rebuilt, rebuiltType, rebuiltPose);
            if (old != XR_NULL_HANDLE) xrDestroySpace(old);
            ALOGI("Floor origin applied on frame retry (offset %.3f m)", _floorOffsetY);
        } else if (rebuilt != XR_NULL_HANDLE) {
            xrDestroySpace(rebuilt);  // still eye-level — keep the existing space, retry next frame
        }
    }

    // ── Begin frame ───────────────────────────────────────────────────────────
    XrFrameBeginInfo beginInfo = { XR_TYPE_FRAME_BEGIN_INFO };
    XR_CHECK(xrBeginFrame(_session, &beginInfo));

    // Locate eye views
    XrViewLocateInfo locateInfo = { XR_TYPE_VIEW_LOCATE_INFO };
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime            = frameState.predictedDisplayTime;
    locateInfo.space                  = _appSpace;

    XrViewState viewState = { XR_TYPE_VIEW_STATE };
    uint32_t    viewCount = 2;
    XrView      views[2]  = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    XR_CHECK(xrLocateViews(_session, &locateInfo, &viewState, 2, &viewCount, views));

    // PICO runtimes have been observed returning viewCount < 2 while still
    // marking the pose valid — the unfilled XrView then renders a blank eye.
    static uint32_t sLocateLog = 0;
    if (++sLocateLog % 90 == 1 || viewCount != 2) {
        ALOGI("[XR-EYE] xrLocateViews viewCount=%u posValid=%d oriValid=%d posTracked=%d",
              viewCount,
              !!(viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT),
              !!(viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT),
              !!(viewState.viewStateFlags & XR_VIEW_STATE_POSITION_TRACKED_BIT));
    }

    // Floor diagnostic: the eye Y above the app-space origin. With a true floor
    // origin this is standing eye height (~1.3–1.8 m); if it reads ~0 the
    // runtime's LOCAL_FLOOR is head-referenced (not calibrated to the physical
    // floor) and the STAGE-derived offset below is the real floor height.
    //
    // Sampled once, kFloorDiagSettleFrames in: the probe below creates, locates and
    // destroys reference spaces inside the xrBeginFrame/xrEndFrame window, so it
    // must stay one-shot, and the first frames would feed it an unsettled pose.
    // Re-armed by resetFloorDiagnostic() whenever the app space is rebuilt.
    if (!_loggedEyeHeight && frameState.shouldRender &&
        (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_TRACKED_BIT) &&
        ++_floorDiagFrames >= kFloorDiagSettleFrames) {
        _loggedEyeHeight = true;
        float stageFloor = 0.0f;
        if (deriveFloorOffset(frameState.predictedDisplayTime, &stageFloor)) {
            ALOGI("[XR-DIAG] eye Y above appSpace(type=%d) = %.3f m; STAGE floor offset "
                  "= %.3f m (true floor origin expects eye Y ~1.3-1.8)",
                  (int)_appSpaceType, views[0].pose.position.y, stageFloor);
        } else {
            ALOGI("[XR-DIAG] eye Y above appSpace(type=%d) = %.3f m; STAGE floor offset "
                  "unavailable (true floor origin expects eye Y ~1.3-1.8)",
                  (int)_appSpaceType, views[0].pose.position.y);
        }
    }

    // Report tracking to the AR scene the way VROSceneRendererARCore does from its
    // camera. Without this, the only report JS ever got was the forced one
    // setDelegate() sends with the default Unavailable state, so an app gating
    // its UI on onTrackingUpdated stayed "tracking lost" for the whole session.
    // setTrackingState() drops repeats, so calling it every frame is cheap.
    if (std::shared_ptr<VROARScene> trackedScene = _arScene.lock()) {
        const XrViewStateFlags flags = viewState.viewStateFlags;
        VROARTrackingState trackingState = VROARTrackingState::Unavailable;
        if ((flags & XR_VIEW_STATE_POSITION_TRACKED_BIT) &&
            (flags & XR_VIEW_STATE_ORIENTATION_TRACKED_BIT)) {
            trackingState = VROARTrackingState::Normal;
        } else if ((flags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                   (flags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
            trackingState = VROARTrackingState::Limited;
        }
        trackedScene->setTrackingState(trackingState, VROARTrackingStateReason::None, false);
    }

    // What the capture's passthrough background needs: the recorded (left) eye's field of
    // view and the distance between the eyes.
    if ((viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) && viewCount == 2) {
        std::lock_guard<std::mutex> lock(_eyeCacheMutex);
        _leftEyeFov = views[0].fov;
        float dx = views[1].pose.position.x - views[0].pose.position.x;
        float dy = views[1].pose.position.y - views[0].pose.position.y;
        float dz = views[1].pose.position.z - views[0].pose.position.z;
        _ipd = std::sqrt(dx * dx + dy * dy + dz * dz);
        _eyeCacheValid = true;
    }

    // Drive the Quest MR (AR) session: query XR_EXT_plane_detection and fan
    // detected planes through the VROARScene anchor pipeline. Runs before
    // prepareFrame() so anchor node transforms are current for this frame.
    if (_arSession) {
        _arSession->setDisplayTime(frameState.predictedDisplayTime);
        if (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) {
            _arSession->setHeadPosition((xrVec3ToVRO(views[0].pose.position) +
                                         xrVec3ToVRO(views[1].pose.position)).scale(0.5f));
        }
        _arSession->updateFrame();
    }

    // Render each eye if views are valid
    std::vector<XrCompositionLayerProjectionView> projViews(2);

    bool viewsValid =
        (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
        (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);

    if (viewsValid && frameState.shouldRender) {
        // ── Prepare the Viro renderer (once per frame, before any eye render) ─
        // Use the left eye pose/fov to drive scene-level preparation (culling,
        // animation ticks, physics, etc.). Per-eye projection is applied in renderEye.
        if (_renderer && _renderer->hasRenderContext()) {
            VROViewport leftViewport(0, 0, _swapchains[0].width, _swapchains[0].height);

            // Convert OpenXR half-angle tangents (radians, signed) → degrees, positive
            constexpr float kRad2Deg = 180.0f / M_PI;
            const XrFovf &fov0 = views[0].fov;
            VROFieldOfView viroFov(
                -fov0.angleLeft  * kRad2Deg,   // left  half-angle (positive)
                 fov0.angleRight * kRad2Deg,   // right half-angle
                -fov0.angleDown  * kRad2Deg,   // bottom half-angle
                 fov0.angleUp    * kRad2Deg    // top half-angle
            );
            // headRotation must be rotation-only. VROMatrix4f::multiply(VROVector3f) always
            // adds the matrix's translation column (m[12..14]), so passing the full pose
            // matrix shifts the computed camera forward/up vectors by the head's stage-space
            // position (~1.6 m on Y), tilting the frustum upward and culling objects placed
            // at (0, 0, -2). Strip translation so only orientation drives the frustum.
            // Per-eye view matrices (which include head position) are computed in renderEye().
            VROMatrix4f headPoseMatrix  = xrPoseToMatrix(views[0].pose);
            headPoseMatrix[12] = 0.0f;
            headPoseMatrix[13] = 0.0f;
            headPoseMatrix[14] = 0.0f;
            VROMatrix4f leftProjMatrix  = xrFovToProjection(fov0);

            // The translation stripped above still has to reach the camera, or the
            // frustum and camera_position stay at the app-space origin.
            if (_pointOfView) {
                // VRTScene.setPointOfView(null) fires when a <ViroCamera> unmounts,
                // which would silently drop the camera back to that origin — the floor
                // — for the rest of the session. Re-assert ours only when nothing else
                // owns the POV, so an app-supplied ViroCamera still wins.
                if (!_renderer->getPointOfView()) {
                    _renderer->setPointOfView(_pointOfView);
                }
                if (_pointOfView->getCamera()) {
                    VROVector3f midEye = (xrVec3ToVRO(views[0].pose.position) +
                                          xrVec3ToVRO(views[1].pose.position)).scale(0.5f);
                    _pointOfView->getCamera()->setPosition(midEye);
                }
            }

            _renderer->prepareFrame(_frame++, leftViewport, viroFov,
                                    headPoseMatrix, leftProjMatrix, _driver);
        }

        // Process input after prepareFrame so the camera is valid for hit-testing.
        if (_inputController && _renderer && _renderer->hasRenderContext()) {
            bool handUpdate = _handUpdate && _handUpdate->isEnabled();
            _inputController->setCaptureHandJoints(handUpdate);
            _inputController->onProcess(_session, _appSpace,
                                         frameState.predictedDisplayTime,
                                         _renderer->getCamera());
            if (_handUpdate) {
                // Also while off, so it starts afresh when switched on again.
                _handUpdate->onFrame(_inputController->getHandJoints(),
                                     frameState.predictedDisplayTime);
            }
        }

        reportHandJoints(frameState.predictedDisplayTime);
        reportSpatialStylus(frameState.predictedDisplayTime);

        // Locate the hands at this frame's predicted display time (the time
        // the views were located at) for the depth prepass in each eye.
        if (_handOcclusion) {
            bool handTracking = _inputController && _inputController->isHandTrackingEnabled();
            _handOcclusion->update(_appSpace, frameState.predictedDisplayTime,
                                   _passthroughEnabled && handTracking);
        }

        for (uint32_t eye = 0; eye < 2; ++eye) {
            renderEye((int)eye, views[eye], _swapchains[eye]);

            projViews[eye]                  = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
            projViews[eye].pose             = views[eye].pose;
            projViews[eye].fov              = views[eye].fov;
            projViews[eye].subImage.swapchain              = _swapchains[eye].handle;
            projViews[eye].subImage.imageRect.offset       = { 0, 0 };
            projViews[eye].subImage.imageRect.extent       = {
                (int32_t)_swapchains[eye].width,
                (int32_t)_swapchains[eye].height
            };
            projViews[eye].subImage.imageArrayIndex = 0;
        }

        // Tick the frame scheduler so that queued tasks (texture hydration,
        // model load callbacks, etc.) are processed. Must be called after
        // prepareFrame() and after all eye rendering is done.
        if (_renderer && _renderer->hasRenderContext()) {
            _renderer->endFrame(_driver);
        }
    }

    // ── End frame — assemble layer list ──────────────────────────────────────
    std::vector<const XrCompositionLayerBaseHeader *> layers;

    // Passthrough layer (behind projection)
    XrCompositionLayerPassthroughFB ptLayerComp = {
        XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB
    };
    if (_passthroughEnabled && _passthroughLayer != XR_NULL_HANDLE) {
        ptLayerComp.layerHandle = _passthroughLayer;
        ptLayerComp.flags       = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&ptLayerComp));
    }

    // Projection layer (3D scene)
    XrCompositionLayerProjection projLayer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    if (viewsValid && frameState.shouldRender) {
        projLayer.space      = _appSpace;
        projLayer.viewCount  = 2;
        projLayer.views      = projViews.data();
        // When passthrough is on, the scene is rendered with a transparent clear
        // (alpha 0). Tell the compositor to honor the layer's alpha channel so
        // passthrough shows through empty regions; otherwise the layer is treated
        // as opaque and hides the room. The eye buffer holds premultiplied
        // colour (see VRODriverOpenGL::applyBlendFunction), which is the
        // compositor's default, so UNPREMULTIPLIED_ALPHA is not set.
        if (_passthroughEnabled) {
            projLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        }
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projLayer));
    }

    // Native compositor panels are independent OpenXR swapchains, not Viro
    // scene meshes. Fail closed if runtime advertises no remaining layer slots.
    // Panels left without a slot are reported Evicted (and given a scene
    // fallback) instead of being dropped silently.
    if (_panelCompositor && frameState.shouldRender && viewsValid) {
        const uint32_t used = static_cast<uint32_t>(layers.size());
        const bool capped = _layerLimitCap != 0 && _layerLimitCap < _maxCompositorLayers;
        const uint32_t maxLayers = capped ? _layerLimitCap : _maxCompositorLayers;
        const uint32_t freeSlots = maxLayers > used ? maxLayers - used : 0;
        _panelCompositor->appendLayers(_appSpace, freeSlots,
                                       frameState.predictedDisplayPeriod, layers,
                                       capped ? VROOpenXRPanelEvictionReason::LayerLimitExceeded
                                              : VROOpenXRPanelEvictionReason::LayerBudget);
    }

    XrFrameEndInfo endInfo = { XR_TYPE_FRAME_END_INFO };
    endInfo.displayTime          = frameState.predictedDisplayTime;
    // Passthrough blend: on Meta/PICO the FB passthrough layer is an underlay,
    // so the blend mode stays OPAQUE. On runtimes without that extension
    // (Android XR, Snapdragon Spaces glasses) the real world is composited
    // behind the projection layer via ALPHA_BLEND — requested only when the
    // view config actually enumerated it.
    endInfo.environmentBlendMode =
        (_passthroughEnabled && _passthroughLayer == XR_NULL_HANDLE &&
         _alphaBlendAvailable)
            ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
            : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount  = (uint32_t)layers.size();
    // OpenXR spec: layers must be NULL when layerCount==0
    endInfo.layers      = layers.empty() ? nullptr : layers.data();

    static uint32_t sFrameLog = 0;
    if (sFrameLog++ < 10 || (sFrameLog % 90 == 0)) {
        ALOGV("xrEndFrame: state=%d shouldRender=%d viewsValid=%d layerCount=%u",
              (int)_sessionState, (int)frameState.shouldRender,
              (int)viewsValid, endInfo.layerCount);
    }

    XrResult endResult = xrEndFrame(_session, &endInfo);
    if (retiredSpace != XR_NULL_HANDLE) {
        xrDestroySpace(retiredSpace);
    }
    if (endResult == XR_ERROR_LAYER_LIMIT_EXCEEDED && endInfo.layerCount > 1) {
        // The runtime accepted fewer layers than maxLayerCount promised. Cap
        // the next frames one below this count; the panels that no longer fit
        // are reported Evicted with this reason. This frame is lost.
        _layerLimitCap = endInfo.layerCount - 1;
        ALOGE("xrEndFrame: XR_ERROR_LAYER_LIMIT_EXCEEDED with %u layers; capping at %u",
              endInfo.layerCount, _layerLimitCap);
    }
    if (XR_FAILED(endResult)) {
        ALOGE("xrEndFrame FAILED: result=%d state=%d shouldRender=%d layerCount=%u",
              (int)endResult, (int)_sessionState,
              (int)frameState.shouldRender, endInfo.layerCount);
        return;
    }
    updateBoundaryVisibility(ptLayerComp.layerHandle != XR_NULL_HANDLE);
}

void VROSceneRendererOpenXR::renderEye(int eyeIndex,
                                        const XrView &view,
                                        VROOpenXRSwapchain &swapchain) {
    // ── Acquire swapchain image ───────────────────────────────────────────────
    // Failure must bail, not fall through: continuing with a stale imageIndex
    // renders into an image the compositor may still own, and the submitted
    // eye view then shows whatever that buffer last held — on this runtime,
    // transparent → that eye displays raw passthrough while the other eye is
    // fine. Whichever eye's acquire fails varies frame to frame, so the blank
    // eye alternates between sessions.
    XrSwapchainImageAcquireInfo acquireInfo = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    uint32_t imageIndex = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(swapchain.handle, &acquireInfo, &imageIndex))) {
        ALOGE("OpenXR: eye %d swapchain acquire failed — skipping eye render", eyeIndex);
        return;
    }

    XrSwapchainImageWaitInfo waitInfo = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(swapchain.handle, &waitInfo))) {
        // Acquire already succeeded — the image is ours; release it or the
        // swapchain pool drains by one each failure and eventually starves.
        ALOGE("OpenXR: eye %d swapchain wait failed — releasing image %u", eyeIndex, imageIndex);
        XrSwapchainImageReleaseInfo releaseInfo = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(swapchain.handle, &releaseInfo);
        return;
    }

    // ── Bind the FBO for this eye ─────────────────────────────────────────────
    GLuint colorTex = swapchain.images[imageIndex].image;

    auto display = _openxrDriver->getOpenXRDisplay();
    display->setSwapchainImage(colorTex,
                                (GLsizei)swapchain.width,
                                (GLsizei)swapchain.height);
    VROViewport viewport(0, 0, swapchain.width, swapchain.height);
    display->setViewport(viewport);
    display->bind();

    // For passthrough (MR), explicitly clear the swapchain to TRANSPARENT. Viro's
    // base render pass (VROPortalTreeRenderPass) never clears the colour buffer —
    // it assumes an opaque background fills the view (a skybox, or the camera quad
    // on ARCore). An AR scene on Quest has neither, so without this the swapchain
    // keeps stale opaque content and the projection layer hides passthrough. We
    // clear here, after bind, so the subsequent scene geometry draws on top and
    // empty regions stay alpha 0 — letting the passthrough layer beneath show.
    // (The transparent clear for passthrough is done inside display->bind() above,
    // via setClearAlpha(0) — that's the authoritative per-frame clear.)

    // ── Compute view + projection matrices ───────────────────────────────────
    // viewMatrix = inverted pose (world→eye transform for rendering)
    VROMatrix4f viewMatrix = xrPoseToMatrix(view.pose).invert();
    VROMatrix4f projMatrix = xrFovToProjection(view.fov);

    // Per-eye diagnostic: pose X should differ by ~IPD (~0.06m), FOV should be
    // non-degenerate, and the FBO must be complete after bind. A blank eye on
    // PICO means one of these is wrong — pose/FOV zeroed, image index out of
    // range, or the attachment silently incomplete.
    static uint32_t sEyeLog = 0;
    if (++sEyeLog % 90 == 1) {
        GLenum fboStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        ALOGI("[XR-EYE] eye=%d img=%u tex=%u fbo=0x%x pose=(%.3f,%.3f,%.3f) "
              "fov(L=%.3f,R=%.3f,U=%.3f,D=%.3f) vp=%dx%d",
              eyeIndex, imageIndex, colorTex, fboStatus,
              view.pose.position.x, view.pose.position.y, view.pose.position.z,
              view.fov.angleLeft, view.fov.angleRight,
              view.fov.angleUp, view.fov.angleDown,
              (int)swapchain.width, (int)swapchain.height);
    }

    // ── Render the Viro scene for this eye ───────────────────────────────────
    if (_renderer && _renderer->hasRenderContext()) {
        VROEyeType eyeType = (eyeIndex == 0) ? VROEyeType::Left : VROEyeType::Right;
        _renderer->renderEye(eyeType, viewMatrix, projMatrix, viewport, _driver);
    } else {
        // Renderer not yet initialized — clear to black so the swapchain is valid.
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    display->discardDepth();

    // ── Release swapchain image ───────────────────────────────────────────────
    XrSwapchainImageReleaseInfo releaseInfo = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    XR_CHECK(xrReleaseSwapchainImage(swapchain.handle, &releaseInfo));
}
