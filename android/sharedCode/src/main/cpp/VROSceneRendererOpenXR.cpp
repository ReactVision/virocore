// VROSceneRendererOpenXR.cpp
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#include "VROSceneRendererOpenXR.h"

#include <android/log.h>
#include <algorithm>
#include <cstring>
#include <sys/prctl.h>
#include <unistd.h>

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
#define ALOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, LOG_TAG, __VA_ARGS__)

// ──────────────────────────────────────────────────────────────────────────────
// Required extensions
// ──────────────────────────────────────────────────────────────────────────────

static const char *const kRequiredExtensions[] = {
    XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,   // GLES context binding (mandatory)
    XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
};
static constexpr uint32_t kRequiredExtensionCount =
    sizeof(kRequiredExtensions) / sizeof(kRequiredExtensions[0]);

static constexpr const char *const kOptionalExtensions[] = {
    XR_FB_PASSTHROUGH_EXTENSION_NAME,           // mixed reality (Quest 2 BW, Quest 3 color)
    XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME,  // 90 / 120 Hz mode
    XR_EXT_HAND_TRACKING_EXTENSION_NAME,        // M3: skeletal hand tracking (26 joints)
    XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME,     // M3: aim pose + pinch strength from runtime
    XR_EXT_PLANE_DETECTION_EXTENSION_NAME,      // M5: real-time plane detection (cross-vendor)
    XR_FB_SCENE_EXTENSION_NAME,                 // M5: Meta room model (Space Setup) — bbox/boundary/labels
    XR_ANDROID_TRACKABLES_EXTENSION_NAME,       // Android XR: planes the runtime tracks continuously
    XR_FB_SPATIAL_ENTITY_EXTENSION_NAME,        // M5: spatial entity components
    XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME,  // M5: query stored room entities
    XR_FB_SCENE_CAPTURE_EXTENSION_NAME,         // requestSpaceSetup(): ask Horizon OS to run Space Setup
    XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, // eye-gaze ray as an onHover source (Quest Pro only)
    XR_META_BOUNDARY_VISIBILITY_EXTENSION_NAME, // hide the boundary while passthrough shows the room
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
                                               jobject view, jobject activity, JNIEnv *env)
    : _gvrAudio(gvrAudio)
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
    _inputController->createActionSet(_instance, _session, _eyeGazeSupported);
    initHandTracking();  // no-op if XR_EXT_hand_tracking not available on this device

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

    // Point-of-view node for the head position; updated each frame in renderFrame().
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

    // Verify required extensions are present
    for (uint32_t i = 0; i < kRequiredExtensionCount; ++i) {
        bool found = false;
        for (auto &ext : availableExts) {
            if (strcmp(ext.extensionName, kRequiredExtensions[i]) == 0) {
                found = true; break;
            }
        }
        if (!found) {
            ALOGE("Required OpenXR extension not available: %s",
                  kRequiredExtensions[i]);
            return false;
        }
    }

    // Build the extension list: required + available optionals
    std::vector<const char *> enabledExts(kRequiredExtensions,
                                           kRequiredExtensions + kRequiredExtensionCount);
    for (auto *optExt : kOptionalExtensions) {
        for (auto &ext : availableExts) {
            if (strcmp(ext.extensionName, optExt) == 0) {
                enabledExts.push_back(optExt);
                ALOGV("Optional extension enabled: %s", optExt);
                if (strcmp(optExt, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0)
                    _handTrackingAvailable = true;
                if (strcmp(optExt, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME) == 0)
                    _handAimExtAvailable = true;
                if (strcmp(optExt, XR_EXT_PLANE_DETECTION_EXTENSION_NAME) == 0)
                    _planeDetectionAvailable = true;
                if (strcmp(optExt, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME) == 0)
                    _timespecConversionAvailable = true;
                if (strcmp(optExt, XR_FB_SCENE_EXTENSION_NAME) == 0)
                    _fbSceneAvailable = true;
                if (strcmp(optExt, XR_ANDROID_TRACKABLES_EXTENSION_NAME) == 0)
                    _androidTrackablesAvailable = true;
                if (strcmp(optExt, XR_FB_SPATIAL_ENTITY_EXTENSION_NAME) == 0)
                    _fbSpatialEntityAvailable = true;
                if (strcmp(optExt, XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME) == 0)
                    _fbSpatialQueryAvailable = true;
                if (strcmp(optExt, XR_FB_SCENE_CAPTURE_EXTENSION_NAME) == 0)
                    _fbSceneCaptureAvailable = true;
                if (strcmp(optExt, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0)
                    _eyeGazeAvailable = true;
                if (strcmp(optExt, XR_META_BOUNDARY_VISIBILITY_EXTENSION_NAME) == 0)
                    _boundaryVisibilityAvailable = true;
                if (strcmp(optExt, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME) == 0)
                    _handMeshAvailable = true;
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

    XrInstanceCreateInfo createInfo = { XR_TYPE_INSTANCE_CREATE_INFO };
    createInfo.next                    = &androidInfo;
    createInfo.applicationInfo         = appInfo;
    createInfo.enabledExtensionCount   = (uint32_t)enabledExts.size();
    createInfo.enabledExtensionNames   = enabledExts.data();

    XR_RETURN_FALSE(xrCreateInstance(&createInfo, &_instance));
    ALOGV("xrCreateInstance OK");

    // ── Get system (HMD) ──────────────────────────────────────────────────────
    XrSystemGetInfo sysInfo = { XR_TYPE_SYSTEM_GET_INFO };
    sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_RETURN_FALSE(xrGetSystem(_instance, &sysInfo, &_systemId));
    ALOGV("xrGetSystem OK  systemId=%llu", (unsigned long long)_systemId);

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

    // Try to enable passthrough (optional — graceful degradation if unavailable)
    initPassthrough();
    if (_passthroughLayer == XR_NULL_HANDLE) {
        queryPassthroughBlendMode();
    }
    initBoundaryVisibility();

    // Create the Quest MR (AR) session if a plane source is available. Two
    // sources are tried; planes are reported in _stageSpace so anchors land in
    // the same world frame as rendered content:
    //   • XR_EXT_plane_detection — cross-vendor real-time (absent on Meta runtime)
    //   • XR_FB_scene + spatial_entity(_query) — Meta room model (Space Setup)
    //   • XR_ANDROID_trackables — Android XR planes, tracked continuously
    bool fbSceneUsable = _fbSceneAvailable && _fbSpatialEntityAvailable &&
                         _fbSpatialQueryAvailable;
    if (_planeDetectionAvailable || fbSceneUsable || _androidTrackablesAvailable) {
        _arSession = std::make_shared<VROARSessionOpenXR>();
        bool ext = _planeDetectionAvailable &&
                   _arSession->initPlaneDetection(_instance, _session, _stageSpace);
        bool fb  = fbSceneUsable &&
                   _arSession->initSceneDetection(_instance, _session, _stageSpace);
        bool android = _androidTrackablesAvailable &&
                       _arSession->initTrackablePlanes(_instance, _session, _stageSpace);
        if (!ext && !fb && !android) {
            ALOGW("No usable plane source initialised — AR planes disabled");
            _arSession.reset();
        } else {
            ALOGV("AR plane source: EXT=%d FB_scene=%d ANDROID_trackables=%d",
                  (int)ext, (int)fb, (int)android);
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

    return true;
}

bool VROSceneRendererOpenXR::initHandTracking() {
    if (!_handTrackingAvailable || !_inputController) return false;
    bool ok = _inputController->initHandTracking(_instance, _session, _handAimExtAvailable);
    ALOGV("Hand tracking init: %s (aim ext: %s)", ok ? "OK" : "FAILED",
          _handAimExtAvailable ? "yes" : "no");
    return ok;
}

bool VROSceneRendererOpenXR::createReferenceSpace() {
    // Use LOCAL space so the Viro world origin matches the eye level at session start.
    // STAGE space places Y=0 at the floor (~1.6 m below the eye), which causes objects
    // placed at Viro world (0,0,-2) to appear ~39° below the horizon — near or past
    // the bottom of the Quest 3's physical FOV. LOCAL space matches every other Viro
    // platform's convention (camera at scene origin, looking forward).
    // Floor-relative placement (STAGE) can be addressed in a dedicated M-series milestone.
    XrReferenceSpaceCreateInfo spaceInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    spaceInfo.referenceSpaceType    = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace  = { {0, 0, 0, 1}, {0, 0, 0} };  // identity

    XrResult r = xrCreateReferenceSpace(_session, &spaceInfo, &_stageSpace);
    if (XR_FAILED(r)) {
        ALOGE("LOCAL reference space creation failed: %d", r);
        return false;
    }
    _spaceOffset     = spaceInfo.poseInReferenceSpace;
    _roomMovePending = false;
    ALOGV("Reference space created (LOCAL — eye-level origin)");
    return true;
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

    // Choose swapchain format: prefer sRGB, fall back to RGBA8
    uint32_t fmtCount = 0;
    xrEnumerateSwapchainFormats(_session, 0, &fmtCount, nullptr);
    std::vector<int64_t> formats(fmtCount);
    xrEnumerateSwapchainFormats(_session, fmtCount, &fmtCount, formats.data());

    int64_t chosenFormat = GL_RGBA8;
    for (int64_t f : formats) {
        if (f == GL_SRGB8_ALPHA8_EXT) { chosenFormat = f; break; }
    }
    ALOGV("Swapchain format: 0x%llx", (long long)chosenFormat);

    // Create one swapchain per eye
    for (uint32_t eye = 0; eye < 2; ++eye) {
        auto &view  = viewConfigs[eye];
        auto &sc    = _swapchains[eye];

        sc.width  = view.recommendedImageRectWidth;
        sc.height = view.recommendedImageRectHeight;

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

        // Enumerate swapchain images (GL textures)
        uint32_t imgCount = 0;
        xrEnumerateSwapchainImages(sc.handle, 0, &imgCount, nullptr);
        sc.images.resize(imgCount, { XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR });
        xrEnumerateSwapchainImages(sc.handle, imgCount, &imgCount,
            reinterpret_cast<XrSwapchainImageBaseHeader *>(sc.images.data()));

        ALOGV("Eye %u: swapchain %ux%u  %u images", eye, sc.width, sc.height, imgCount);
    }
    return true;
}

bool VROSceneRendererOpenXR::initPassthrough() {
    // Extension functions are NOT direct API calls — they must be loaded via
    // xrGetInstanceProcAddr. The extension guard (XR_FB_passthrough) was already
    // checked during instance creation; if we reach here it was enabled.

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

// A runtime without XR_FB_passthrough can still show the room: a headset that blends
// the scene over its cameras offers ALPHA_BLEND (or ADDITIVE) as an environment blend
// mode, and the frame is then submitted with it instead of with a passthrough layer.
void VROSceneRendererOpenXR::queryPassthroughBlendMode() {
    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateEnvironmentBlendModes(_instance, _systemId,
                                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                   0, &count, nullptr)) || count == 0) {
        return;
    }
    std::vector<XrEnvironmentBlendMode> modes(count);
    if (XR_FAILED(xrEnumerateEnvironmentBlendModes(_instance, _systemId,
                                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                   count, &count, modes.data()))) {
        return;
    }
    for (XrEnvironmentBlendMode preferred : { XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND,
                                              XR_ENVIRONMENT_BLEND_MODE_ADDITIVE }) {
        if (std::find(modes.begin(), modes.begin() + count, preferred) != modes.begin() + count) {
            _passthroughBlendMode = preferred;
            ALOGV("Passthrough through environment blend mode %d", (int)preferred);
            return;
        }
    }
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
    const bool blendPassthrough = _passthroughLayer == XR_NULL_HANDLE &&
                                  _passthroughBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    if (blendPassthrough) {
        // No layer to start or pause: the blend mode chosen at xrEndFrame does it.
        _passthroughEnabled = enabled;
        if (_openxrDriver) {
            auto display = _openxrDriver->getOpenXRDisplay();
            if (display) display->setClearAlpha(enabled ? 0.0f : 1.0f);
        }
        ALOGV("setPassthroughEnabled: %s (blend mode %d)", enabled ? "true" : "false",
              (int)_passthroughBlendMode);
        return;
    }
    if (_passthrough == XR_NULL_HANDLE || _passthroughLayer == XR_NULL_HANDLE) {
        ALOGW("setPassthroughEnabled(%s): XR_FB_passthrough not available on this device",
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

// ──────────────────────────────────────────────────────────────────────────────
// Teardown
// ──────────────────────────────────────────────────────────────────────────────

void VROSceneRendererOpenXR::destroySwapchains() {
    for (auto &sc : _swapchains) {
        if (sc.handle != XR_NULL_HANDLE) {
            xrDestroySwapchain(sc.handle);
            sc.handle = XR_NULL_HANDLE;
        }
        sc.images.clear();
    }
}

void VROSceneRendererOpenXR::destroySession() {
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
    destroySwapchains();
    if (_stageSpace != XR_NULL_HANDLE) {
        xrDestroySpace(_stageSpace);
        _stageSpace = XR_NULL_HANDLE;
    }
    if (_session != XR_NULL_HANDLE) {
        xrDestroySession(_session);
        _session = XR_NULL_HANDLE;
    }
}

void VROSceneRendererOpenXR::destroyEGLContext() {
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
    if (!_xrConvertTimespecTimeToTime || _session == XR_NULL_HANDLE || _stageSpace == XR_NULL_HANDLE) {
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
    if (XR_FAILED(xrLocateSpace(_headSpace, _stageSpace, xrTime, &loc))) {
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
    // The head is located in LOCAL, which the new space's pose is relative to,
    // not in _stageSpace, which an earlier recentre moved away from LOCAL.
    XrReferenceSpaceCreateInfo refInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    refInfo.poseInReferenceSpace = { {0, 0, 0, 1}, {0, 0, 0} };
    XrSpace viewSpace  = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    refInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    bool created = XR_SUCCEEDED(xrCreateReferenceSpace(_session, &refInfo, &viewSpace));
    refInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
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

    // Create a new LOCAL space centered at current head XZ position, facing forward.
    XrReferenceSpaceCreateInfo spaceInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.position    = { headLoc.pose.position.x,
                                                    0.0f,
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

    // LOCAL stays put, so a point fixed in the room keeps its LOCAL coordinates
    // and its scene coordinates move, as after a system recentre.
    VROMatrix4f move = xrPoseToMatrix(spaceInfo.poseInReferenceSpace).invert()
        .multiply(xrPoseToMatrix(_spaceOffset));
    _roomMoveAt      = _roomMovePending ? std::max(_roomMoveAt, time) : time;
    _roomMove        = _roomMovePending ? move.multiply(_roomMove) : move;
    _roomMovePending = true;

    XrSpace oldSpace = _stageSpace;
    _stageSpace  = newSpace;
    _spaceOffset = spaceInfo.poseInReferenceSpace;
    if (_arSession) {
        _arSession->replaceBaseSpace(newSpace);
    }
    ALOGV("recenterTracking: recentered (yaw=%.2f rad)", yaw);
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
                auto *change =
                    reinterpret_cast<XrEventDataReferenceSpaceChangePending *>(&event);
                ALOGV("Reference space change pending (type %d, pose valid %d)",
                      (int)change->referenceSpaceType, (int)change->poseValid);
                // A recentre moves LOCAL, the space the scene is drawn in.
                if (change->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                    if (_arSession) {
                        _arSession->onBaseSpaceChangePending(change->changeTime);
                    }
                    if (change->poseValid) {
                        // poseInPreviousSpace is the new LOCAL origin in the old one.
                        // _stageSpace keeps its offset from whichever LOCAL is current.
                        VROMatrix4f offset = xrPoseToMatrix(_spaceOffset);
                        VROMatrix4f move = offset.invert()
                            .multiply(xrPoseToMatrix(change->poseInPreviousSpace).invert())
                            .multiply(offset);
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
            case XR_TYPE_EVENT_DATA_BOUNDARY_VISIBILITY_CHANGED_META: {
                auto *boundaryEvent =
                    reinterpret_cast<XrEventDataBoundaryVisibilityChangedMETA *>(&event);
                _boundaryVisibility = boundaryEvent->boundaryVisibility;
                ALOGV("Boundary visibility changed: %d", (int)_boundaryVisibility);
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
            XR_CHECK(xrBeginSession(_session, &beginInfo));
            _sessionRunning = true;
            ALOGV("Session began");
            break;
        }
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

// ──────────────────────────────────────────────────────────────────────────────
// Frame render
// ──────────────────────────────────────────────────────────────────────────────

void VROSceneRendererOpenXR::renderFrame() {
    // Drain pending renderer tasks (setSceneController, texture uploads, etc.)
    // submitted via VROPlatformDispatchAsyncRenderer from any thread.
    VROPlatformDrainRendererQueue();

    // ── Wait for the display ──────────────────────────────────────────────────
    XrFrameWaitInfo waitInfo  = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState    frameState= { XR_TYPE_FRAME_STATE };
    XR_CHECK(xrWaitFrame(_session, &waitInfo, &frameState));

    // Applied here, before anything this frame uses _stageSpace
    XrSpace retiredSpace = _recenterRequested.exchange(false)
        ? applyRecenter(frameState.predictedDisplayTime)
        : XR_NULL_HANDLE;

    if (_roomMovePending && frameState.predictedDisplayTime >= _roomMoveAt) {
        _roomMovePending = false;
        notifyRoomMoved(_roomMove);
    }

    // ── Begin frame ───────────────────────────────────────────────────────────
    XrFrameBeginInfo beginInfo = { XR_TYPE_FRAME_BEGIN_INFO };
    XR_CHECK(xrBeginFrame(_session, &beginInfo));

    // Locate eye views
    XrViewLocateInfo locateInfo = { XR_TYPE_VIEW_LOCATE_INFO };
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime            = frameState.predictedDisplayTime;
    locateInfo.space                  = _stageSpace;

    XrViewState viewState = { XR_TYPE_VIEW_STATE };
    uint32_t    viewCount = 2;
    XrView      views[2]  = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    XR_CHECK(xrLocateViews(_session, &locateInfo, &viewState, 2, &viewCount, views));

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

            // The head position stripped above reaches the camera through the
            // point-of-view node. Use the mid-eye point.
            VROVector3f midEye = (xrVec3ToVRO(views[0].pose.position) +
                                  xrVec3ToVRO(views[1].pose.position)).scale(0.5f);
            _pointOfView->getCamera()->setPosition(midEye);

            _renderer->prepareFrame(_frame++, leftViewport, viroFov,
                                    headPoseMatrix, leftProjMatrix, _driver);
        }

        // Process input after prepareFrame so the camera is valid for hit-testing.
        if (_inputController && _renderer && _renderer->hasRenderContext()) {
            bool handUpdate = _handUpdate && _handUpdate->isEnabled();
            _inputController->setCaptureHandJoints(handUpdate);
            _inputController->onProcess(_session, _stageSpace,
                                         frameState.predictedDisplayTime,
                                         _renderer->getCamera());
            if (_handUpdate) {
                // Also while off, so it starts afresh when switched on again.
                _handUpdate->onFrame(_inputController->getHandJoints(),
                                     frameState.predictedDisplayTime);
            }
        }

        // Locate the hands at this frame's predicted display time (the time
        // the views were located at) for the depth prepass in each eye.
        if (_handOcclusion) {
            bool handTracking = _inputController && _inputController->isHandTrackingEnabled();
            _handOcclusion->update(_stageSpace, frameState.predictedDisplayTime,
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
        projLayer.space      = _stageSpace;
        projLayer.viewCount  = 2;
        projLayer.views      = projViews.data();
        // When passthrough is on, the scene is rendered with a transparent clear
        // (alpha 0). Tell the compositor to honor the layer's alpha channel so
        // passthrough shows through empty regions; otherwise the layer is treated
        // as opaque and hides the room.
        if (_passthroughEnabled) {
            projLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        }
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projLayer));
    }

    XrFrameEndInfo endInfo = { XR_TYPE_FRAME_END_INFO };
    endInfo.displayTime          = frameState.predictedDisplayTime;
    // Passthrough is supplied as a composition layer (underlay) beneath the
    // projection layer, so the environment blend mode stays OPAQUE. The projection
    // layer's SOURCE_ALPHA bit + the display's transparent clear (alpha 0 in empty
    // regions) let the passthrough layer show through where there's no geometry.
    endInfo.environmentBlendMode =
        (_passthroughEnabled && _passthroughLayer == XR_NULL_HANDLE)
            ? _passthroughBlendMode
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
    XrSwapchainImageAcquireInfo acquireInfo = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    uint32_t imageIndex = 0;
    XR_CHECK(xrAcquireSwapchainImage(swapchain.handle, &acquireInfo, &imageIndex));

    XrSwapchainImageWaitInfo waitInfo = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitInfo.timeout = XR_INFINITE_DURATION;
    XR_CHECK(xrWaitSwapchainImage(swapchain.handle, &waitInfo));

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
