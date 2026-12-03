// Reports what the Android XR runtime offers: instance extensions, system
// properties, blend modes and view configuration. The result is returned as
// text and written to logcat under the tag "AndroidXRProbe".

#include <jni.h>
#include <android/log.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <EGL/egl.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#define TAG "AndroidXRProbe"

namespace {

std::string resultName(XrInstance instance, XrResult result) {
    char buffer[XR_MAX_RESULT_STRING_SIZE] = {};
    if (XR_SUCCEEDED(xrResultToString(instance, result, buffer))) {
        return buffer;
    }
    return std::to_string((int)result);
}

const char *blendModeName(XrEnvironmentBlendMode mode) {
    switch (mode) {
        case XR_ENVIRONMENT_BLEND_MODE_OPAQUE:      return "OPAQUE";
        case XR_ENVIRONMENT_BLEND_MODE_ADDITIVE:    return "ADDITIVE";
        case XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND: return "ALPHA_BLEND";
        default:                                    return "UNKNOWN";
    }
}

bool hasExtension(const std::vector<XrExtensionProperties> &all, const char *name) {
    return std::any_of(all.begin(), all.end(), [&](const XrExtensionProperties &p) {
        return strcmp(p.extensionName, name) == 0;
    });
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_viro_androidxrtest_MainActivity_nativeProbe(JNIEnv *env, jobject, jobject activity) {
    std::ostringstream out;
    JavaVM *vm = nullptr;
    env->GetJavaVM(&vm);

    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                          (PFN_xrVoidFunction *)&initLoader);
    if (!initLoader) {
        out << "xrInitializeLoaderKHR is not exposed by the loader\n";
        return env->NewStringUTF(out.str().c_str());
    }
    XrLoaderInitInfoAndroidKHR loaderInfo = {XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loaderInfo.applicationVM = vm;
    loaderInfo.applicationContext = activity;
    XrResult result = initLoader((const XrLoaderInitInfoBaseHeaderKHR *)&loaderInfo);
    out << "xrInitializeLoaderKHR: " << resultName(XR_NULL_HANDLE, result) << "\n";
    if (XR_FAILED(result)) {
        return env->NewStringUTF(out.str().c_str());
    }

    uint32_t count = 0;
    result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    std::vector<XrExtensionProperties> extensions(count, {XR_TYPE_EXTENSION_PROPERTIES});
    if (XR_SUCCEEDED(result)) {
        result = xrEnumerateInstanceExtensionProperties(nullptr, count, &count,
                                                        extensions.data());
    }
    out << "Instance extensions (" << count << "): "
        << resultName(XR_NULL_HANDLE, result) << "\n";
    std::sort(extensions.begin(), extensions.end(),
              [](const XrExtensionProperties &a, const XrExtensionProperties &b) {
                  return strcmp(a.extensionName, b.extensionName) < 0;
              });
    for (const XrExtensionProperties &ext : extensions) {
        out << "  " << ext.extensionName << " v" << ext.extensionVersion << "\n";
    }

    std::vector<const char *> enabled;
    for (const char *wanted : {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
                               XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME}) {
        if (hasExtension(extensions, wanted)) {
            enabled.push_back(wanted);
        } else {
            out << "Missing required extension: " << wanted << "\n";
        }
    }

    XrInstanceCreateInfoAndroidKHR androidInfo = {XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    androidInfo.applicationVM = vm;
    androidInfo.applicationActivity = activity;

    XrInstanceCreateInfo createInfo = {XR_TYPE_INSTANCE_CREATE_INFO};
    createInfo.next = &androidInfo;
    strncpy(createInfo.applicationInfo.applicationName, "AndroidXRProbe",
            XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    strncpy(createInfo.applicationInfo.engineName, "ViroRenderer",
            XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    createInfo.enabledExtensionCount = (uint32_t)enabled.size();
    createInfo.enabledExtensionNames = enabled.data();

    XrInstance instance = XR_NULL_HANDLE;
    result = xrCreateInstance(&createInfo, &instance);
    out << "xrCreateInstance: " << resultName(instance, result) << "\n";
    if (XR_FAILED(result)) {
        return env->NewStringUTF(out.str().c_str());
    }

    XrInstanceProperties instanceProps = {XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(instance, &instanceProps))) {
        out << "Runtime: " << instanceProps.runtimeName << " "
            << XR_VERSION_MAJOR(instanceProps.runtimeVersion) << "."
            << XR_VERSION_MINOR(instanceProps.runtimeVersion) << "."
            << XR_VERSION_PATCH(instanceProps.runtimeVersion) << "\n";
    }

    XrSystemGetInfo systemInfo = {XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    result = xrGetSystem(instance, &systemInfo, &systemId);
    out << "xrGetSystem: " << resultName(instance, result) << "\n";
    if (XR_SUCCEEDED(result)) {
        XrSystemHandTrackingPropertiesEXT handProps = {XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
        XrSystemProperties systemProps = {XR_TYPE_SYSTEM_PROPERTIES};
        if (hasExtension(extensions, XR_EXT_HAND_TRACKING_EXTENSION_NAME)) {
            systemProps.next = &handProps;
        }
        if (XR_SUCCEEDED(xrGetSystemProperties(instance, systemId, &systemProps))) {
            out << "System: " << systemProps.systemName
                << " graphics max " << systemProps.graphicsProperties.maxSwapchainImageWidth
                << "x" << systemProps.graphicsProperties.maxSwapchainImageHeight
                << " layers " << systemProps.graphicsProperties.maxLayerCount
                << " orientationTracking " << (bool)systemProps.trackingProperties.orientationTracking
                << " positionTracking " << (bool)systemProps.trackingProperties.positionTracking << "\n";
            if (systemProps.next) {
                out << "Hand tracking supported: " << (bool)handProps.supportsHandTracking << "\n";
            }
        }

        uint32_t viewConfigCount = 0;
        xrEnumerateViewConfigurations(instance, systemId, 0, &viewConfigCount, nullptr);
        std::vector<XrViewConfigurationType> viewConfigs(viewConfigCount);
        xrEnumerateViewConfigurations(instance, systemId, viewConfigCount, &viewConfigCount,
                                      viewConfigs.data());
        for (XrViewConfigurationType type : viewConfigs) {
            uint32_t viewCount = 0;
            xrEnumerateViewConfigurationViews(instance, systemId, type, 0, &viewCount, nullptr);
            std::vector<XrViewConfigurationView> views(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
            xrEnumerateViewConfigurationViews(instance, systemId, type, viewCount, &viewCount,
                                              views.data());
            out << "View configuration " << (int)type << ": " << viewCount << " views";
            if (viewCount > 0) {
                out << ", recommended " << views[0].recommendedImageRectWidth << "x"
                    << views[0].recommendedImageRectHeight;
            }
            out << "\n";

            uint32_t blendCount = 0;
            xrEnumerateEnvironmentBlendModes(instance, systemId, type, 0, &blendCount, nullptr);
            std::vector<XrEnvironmentBlendMode> blendModes(blendCount);
            xrEnumerateEnvironmentBlendModes(instance, systemId, type, blendCount, &blendCount,
                                             blendModes.data());
            out << "  Blend modes:";
            for (XrEnvironmentBlendMode mode : blendModes) {
                out << " " << blendModeName(mode);
            }
            out << "\n";
        }

        XrGraphicsRequirementsOpenGLESKHR gles = {XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
        PFN_xrGetOpenGLESGraphicsRequirementsKHR getRequirements = nullptr;
        xrGetInstanceProcAddr(instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                              (PFN_xrVoidFunction *)&getRequirements);
        if (getRequirements && XR_SUCCEEDED(getRequirements(instance, systemId, &gles))) {
            out << "OpenGL ES requirements: min "
                << XR_VERSION_MAJOR(gles.minApiVersionSupported) << "."
                << XR_VERSION_MINOR(gles.minApiVersionSupported) << " max "
                << XR_VERSION_MAJOR(gles.maxApiVersionSupported) << "."
                << XR_VERSION_MINOR(gles.maxApiVersionSupported) << "\n";
        }
    }

    xrDestroyInstance(instance);

    std::string text = out.str();
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", text.c_str());
    return env->NewStringUTF(text.c_str());
}
