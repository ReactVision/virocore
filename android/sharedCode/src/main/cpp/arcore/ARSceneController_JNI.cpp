//
//  ARSceneController_JNI.cpp
//  ViroRenderer
//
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

#include <jni/ARImageDatabaseLoaderDelegate.h>
#include <array>
#include <cstdlib>
#include <sstream>
#include "VROCameraImage.h"
#include "ARSceneController_JNI.h"
#include "ARDeclarativePlane_JNI.h"
#include "ARDeclarativeNode_JNI.h"
#include "VROARImperativeSession.h"
#include "VROGeospatialAnchor.h"
#include "Node_JNI.h"
#include "ViroUtils_JNI.h"
#include "ARNode_JNI.h"
#include "Surface_JNI.h"
#include "ARImageTarget_JNI.h"
#include "VROPlatformUtil.h"
#include "arcore/VROARSessionARCore.h"
#include "arcore/VROARCameraARCore.h"
#include "ViroContextAndroid_JNI.h"
#include "VROARWorldMesh.h"
#include "VROVPSAnchorNode.h"
#include "VROARImageTargetAndroid.h"
#include "arcore/ARUtils_JNI.h"
#include "VROARFrame.h"
#include "VROARSessionOpenXR.h"

#if VRO_PLATFORM_ANDROID
#define VRO_METHOD(return_type, method_name) \
  JNIEXPORT return_type JNICALL              \
      Java_com_viro_core_ARScene_##method_name
#else
#define VRO_METHOD(return_type, method_name) \
    return_type ARScene_##method_name
#endif

extern "C" {

VRO_METHOD(VRO_REF(VROARSceneController), nativeCreateARSceneController)(VRO_NO_ARGS) {
    std::shared_ptr<VROARSceneController> arSceneController = std::make_shared<VROARSceneController>();
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(arSceneController->getScene());
    scene->initImperativeSession();

    return VRO_REF_NEW(VROARSceneController, arSceneController);
}

VRO_METHOD(VRO_REF(VROARSceneController), nativeCreateARSceneControllerDeclarative)(VRO_NO_ARGS) {
    std::shared_ptr<VROARSceneController> arSceneController = std::make_shared<VROARSceneController>();
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(arSceneController->getScene());
    scene->initDeclarativeSession();

    return VRO_REF_NEW(VROARSceneController, arSceneController);
}

VRO_METHOD(VRO_REF(VROARSceneDelegate), nativeCreateARSceneDelegate)(VRO_ARGS
                                                                     VRO_REF(VROARSceneController) arSceneControllerPtr) {
    VRO_METHOD_PREAMBLE;

    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    if (arScene->getDeclarativeSession()) {
        std::shared_ptr<ARDeclarativeSceneDelegate> delegate = std::make_shared<ARDeclarativeSceneDelegate>(obj, env);
        arScene->setDelegate(delegate);
        arScene->getDeclarativeSession()->setDelegate(delegate);

        return VRO_REF_NEW(VROARSceneDelegate, delegate);
    }
    else {
        passert (arScene->getImperativeSession() != nullptr);
        std::shared_ptr<ARImperativeSceneDelegate> delegate = std::make_shared<ARImperativeSceneDelegate>(obj, env);
        arScene->setDelegate(delegate);
        arScene->getImperativeSession()->setDelegate(delegate);

        return VRO_REF_NEW(VROARSceneDelegate, delegate);
    }
}

VRO_METHOD(void, nativeDestroyARSceneDelegate)(VRO_ARGS
                                               VRO_REF(VROARSceneDelegate) arSceneDelegatePtr) {
    VRO_REF_DELETE(VROARSceneDelegate, arSceneDelegatePtr);
}

VRO_METHOD(void, nativeDisplayPointCloud)(VRO_ARGS
                                          VRO_REF(VROARSceneController) arSceneControllerPtr,
                                          VRO_BOOL displayPointCloud) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w, displayPointCloud] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();

        if (arScene) {
            arScene->displayPointCloud(displayPointCloud);
        }
    });
}

VRO_METHOD(jboolean, nativeIsGeospatialModeSupported)(VRO_ARGS
                                                      VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();
    if (arSession) {
        return arSession->isGeospatialModeSupported();
    }
    return false;
}

VRO_METHOD(void, nativeSetGeospatialModeEnabled)(VRO_ARGS
                                                 VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                 jboolean enabled) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();
    if (arSession) {
        arSession->setGeospatialModeEnabled(enabled);
    }
}

VRO_METHOD(jint, nativeGetEarthTrackingState)(VRO_ARGS
                                              VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();
    if (arSession) {
        return (jint)arSession->getEarthTrackingState();
    }
    return (jint)VROEarthTrackingState::Stopped;
}

VRO_METHOD(void, nativeGetCameraGeospatialPose)(VRO_ARGS
                                                VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        VROGeospatialPose pose = arSession->getCameraGeospatialPose();
        VROPlatformCallHostFunction(obj, "onGeospatialPoseSuccess", "(DDDDFFFFDDDD)V",
                                    pose.latitude, pose.longitude, pose.altitude, pose.heading,
                                    (float)pose.quaternion.X, (float)pose.quaternion.Y,
                                    (float)pose.quaternion.Z, (float)pose.quaternion.W,
                                    pose.horizontalAccuracy, pose.verticalAccuracy,
                                    pose.headingAccuracy, pose.orientationYawAccuracy);
    } else {
        VROPlatformCallHostFunction(obj, "onGeospatialPoseFailure", "(Ljava/lang/String;)V",
                                    VRO_NEW_STRING("AR Session not initialized"));
    }
}

VRO_METHOD(void, nativeSetLastKnownLocation)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jdouble lat, jdouble lng, jdouble alt,
                                             jdouble horizAcc, jdouble vertAcc,
                                             jdouble heading, jdouble headingAcc) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();
    if (arSession) {
        std::shared_ptr<VROARSessionARCore> arcoreSession =
                std::dynamic_pointer_cast<VROARSessionARCore>(arSession);
        if (arcoreSession) {
            arcoreSession->setLastKnownLocation(lat, lng, alt,
                                                horizAcc, vertAcc,
                                                heading, headingAcc);
        }
    }
}

VRO_METHOD(void, nativeSetCameraHeading)(VRO_ARGS
                                         VRO_REF(VROARSceneController) arSceneControllerPtr,
                                         jdouble heading, jdouble headingAcc) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();
    if (arSession) {
        std::shared_ptr<VROARSessionARCore> arcoreSession =
                std::dynamic_pointer_cast<VROARSessionARCore>(arSession);
        if (arcoreSession) {
            arcoreSession->setCameraHeading(heading, headingAcc);
        }
    }
}

VRO_METHOD(void, nativeCheckVPSAvailability)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jdouble latitude, jdouble longitude) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
        arSession->checkVPSAvailability(latitude, longitude, [weakObj, latitude, longitude](VROVPSAvailability availability) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VROPlatformCallHostFunction(localObj, "onVPSAvailabilityResult", "(DDI)V",
                                        latitude, longitude, (int)availability);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    }
}

VRO_METHOD(void, nativeCreateGeospatialAnchor)(VRO_ARGS
                                               VRO_REF(VROARSceneController) arSceneControllerPtr,
                                               jstring key,
                                               jdouble latitude, jdouble longitude, jdouble altitude,
                                               jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        std::string keyStr = VRO_STRING_STL(key);
        VROQuaternion quat(qx, qy, qz, qw);

        VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);

        arSession->createGeospatialAnchor(latitude, longitude, altitude, quat,
                                          [weakObj, keyStr](std::shared_ptr<VROGeospatialAnchor> anchor) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jAnchorId = VRO_NEW_STRING(anchor->getId().c_str());
            VROVector3f pos = anchor->getTransform().extractTranslation();

            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorSuccess", "(Ljava/lang/String;Ljava/lang/String;IDDDDFFF)V",
                                        jKey, jAnchorId, (int)anchor->getGeospatialType(),
                                        anchor->getLatitude(), anchor->getLongitude(), anchor->getAltitude(), anchor->getHeading(),
                                        pos.x, pos.y, pos.z);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        },
                                          [weakObj, keyStr](std::string error) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jError = VRO_NEW_STRING(error.c_str());

            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorFailure", "(Ljava/lang/String;Ljava/lang/String;)V",
                                        jKey, jError);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    }
}

VRO_METHOD(void, nativeHostGeospatialAnchor)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jstring key,
                                             jdouble latitude, jdouble longitude, jdouble altitude,
                                             jstring altitudeMode) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();
    if (arSession) {
        std::string keyStr = VRO_STRING_STL(key);
        std::string modeStr = VRO_STRING_STL(altitudeMode);
        VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
        arSession->hostGeospatialAnchor(latitude, longitude, altitude, modeStr,
            [weakObj, keyStr](std::string platformUuid) {
                VRO_ENV env = VROPlatformGetJNIEnv();
                VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
                if (VRO_IS_OBJECT_NULL(localObj)) { VRO_DELETE_WEAK_GLOBAL_REF(weakObj); return; }
                VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
                VRO_STRING jUuid = VRO_NEW_STRING(platformUuid.c_str());
                VROPlatformCallHostFunction(localObj, "onHostGeospatialAnchorSuccess", "(Ljava/lang/String;Ljava/lang/String;)V", jKey, jUuid);
                VRO_DELETE_LOCAL_REF(localObj);
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            },
            [weakObj, keyStr](std::string error) {
                VRO_ENV env = VROPlatformGetJNIEnv();
                VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
                if (VRO_IS_OBJECT_NULL(localObj)) { VRO_DELETE_WEAK_GLOBAL_REF(weakObj); return; }
                VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
                VRO_STRING jError = VRO_NEW_STRING(error.c_str());
                VROPlatformCallHostFunction(localObj, "onHostGeospatialAnchorFailure", "(Ljava/lang/String;Ljava/lang/String;)V", jKey, jError);
                VRO_DELETE_LOCAL_REF(localObj);
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            });
    }
}

VRO_METHOD(void, nativeResolveGeospatialAnchor)(VRO_ARGS
                                                VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                jstring key,
                                                jstring platformUuid,
                                                jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        std::string keyStr = VRO_STRING_STL(key);
        std::string uuidStr = VRO_STRING_STL(platformUuid);
        VROQuaternion quat(qx, qy, qz, qw);
        VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);

        arSession->resolveGeospatialAnchor(uuidStr, quat,
                                           [weakObj, keyStr](std::shared_ptr<VROGeospatialAnchor> anchor) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) { VRO_DELETE_WEAK_GLOBAL_REF(weakObj); return; }
            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jAnchorId = VRO_NEW_STRING(anchor->getId().c_str());
            VROVector3f pos = anchor->getTransform().extractTranslation();
            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorSuccess", "(Ljava/lang/String;Ljava/lang/String;IDDDDFFF)V",
                                        jKey, jAnchorId, (int)anchor->getGeospatialType(),
                                        anchor->getLatitude(), anchor->getLongitude(), anchor->getAltitude(), anchor->getHeading(),
                                        pos.x, pos.y, pos.z);
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        },
                                           [weakObj, keyStr](std::string error) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) { VRO_DELETE_WEAK_GLOBAL_REF(weakObj); return; }
            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jError = VRO_NEW_STRING(error.c_str());
            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorFailure", "(Ljava/lang/String;Ljava/lang/String;)V",
                                        jKey, jError);
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    }
}

VRO_METHOD(void, nativeCreateTerrainAnchor)(VRO_ARGS
                                            VRO_REF(VROARSceneController) arSceneControllerPtr,
                                            jstring key,
                                            jdouble latitude, jdouble longitude, jdouble altitudeAboveTerrain,
                                            jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        std::string keyStr = VRO_STRING_STL(key);
        VROQuaternion quat(qx, qy, qz, qw);

        VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);

        arSession->createTerrainAnchor(latitude, longitude, altitudeAboveTerrain, quat,
                                          [weakObj, keyStr](std::shared_ptr<VROGeospatialAnchor> anchor) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jAnchorId = VRO_NEW_STRING(anchor->getId().c_str());
            VROVector3f pos = anchor->getTransform().extractTranslation();

            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorSuccess", "(Ljava/lang/String;Ljava/lang/String;IDDDDFFF)V",
                                        jKey, jAnchorId, (int)anchor->getGeospatialType(),
                                        anchor->getLatitude(), anchor->getLongitude(), anchor->getAltitude(), anchor->getHeading(),
                                        pos.x, pos.y, pos.z);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        },
                                          [weakObj, keyStr](std::string error) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jError = VRO_NEW_STRING(error.c_str());

            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorFailure", "(Ljava/lang/String;Ljava/lang/String;)V",
                                        jKey, jError);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    }
}

VRO_METHOD(void, nativeCreateRooftopAnchor)(VRO_ARGS
                                            VRO_REF(VROARSceneController) arSceneControllerPtr,
                                            jstring key,
                                            jdouble latitude, jdouble longitude, jdouble altitudeAboveRooftop,
                                            jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        std::string keyStr = VRO_STRING_STL(key);
        VROQuaternion quat(qx, qy, qz, qw);

        VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);

        arSession->createRooftopAnchor(latitude, longitude, altitudeAboveRooftop, quat,
                                          [weakObj, keyStr](std::shared_ptr<VROGeospatialAnchor> anchor) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jAnchorId = VRO_NEW_STRING(anchor->getId().c_str());
            VROVector3f pos = anchor->getTransform().extractTranslation();

            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorSuccess", "(Ljava/lang/String;Ljava/lang/String;IDDDDFFF)V",
                                        jKey, jAnchorId, (int)anchor->getGeospatialType(),
                                        anchor->getLatitude(), anchor->getLongitude(), anchor->getAltitude(), anchor->getHeading(),
                                        pos.x, pos.y, pos.z);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        },
                                          [weakObj, keyStr](std::string error) {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }

            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VRO_STRING jError = VRO_NEW_STRING(error.c_str());

            VROPlatformCallHostFunction(localObj, "onGeospatialAnchorFailure", "(Ljava/lang/String;Ljava/lang/String;)V",
                                        jKey, jError);

            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    }
}

VRO_METHOD(void, nativeRemoveGeospatialAnchor)(VRO_ARGS
                                               VRO_REF(VROARSceneController) arSceneControllerPtr,
                                               jstring anchorId) {
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::shared_ptr<VROARSession> arSession = arScene->getARSession();

    if (arSession) {
        std::string anchorIdStr = VRO_STRING_STL(anchorId);
        std::shared_ptr<VROGeospatialAnchor> anchor = std::make_shared<VROGeospatialAnchor>(
            VROGeospatialAnchorType::WGS84, 0, 0, 0, VROQuaternion());
        anchor->setId(anchorIdStr);
        arSession->removeGeospatialAnchor(anchor);
    }
}

// ── Geospatial management helper ─────────────────────────────────────────────

static void rvFireGeoResult(VRO_WEAK weakObj, std::string keyStr,
                             bool success, std::string jsonData, std::string error) {
    VROPlatformDispatchAsyncApplication([weakObj, keyStr, success, jsonData, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            return;
        }
        VRO_STRING jKey  = VRO_NEW_STRING(keyStr.c_str());
        VRO_STRING jJson = VRO_NEW_STRING(jsonData.c_str());
        VRO_STRING jErr  = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(localObj, "onRvGeospatialResult",
            "(Ljava/lang/String;ZLjava/lang/String;Ljava/lang/String;)V",
            jKey, (jboolean)success, jJson, jErr);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
    });
}

VRO_METHOD(void, nativeRvGetGeospatialAnchor)(VRO_ARGS
                                              VRO_REF(VROARSceneController) arSceneControllerPtr,
                                              jstring key_j,
                                              jstring anchorId_j) {
    std::string keyStr    = VRO_STRING_STL(key_j);
    std::string anchorStr = VRO_STRING_STL(anchorId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireGeoResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvGetGeospatialAnchor(anchorStr,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireGeoResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvFindNearbyGeospatialAnchors)(VRO_ARGS
                                                      VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                      jstring key_j,
                                                      jdouble lat, jdouble lng,
                                                      jdouble radius, jint limit) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, lat, lng, radius, limit] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireGeoResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvFindNearbyGeospatialAnchors(lat, lng, radius, (int)limit,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireGeoResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvUpdateGeospatialAnchor)(VRO_ARGS
                                                 VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                 jstring key_j,
                                                 jstring anchorId_j,
                                                 jstring sceneAssetId_j,
                                                 jstring sceneId_j,
                                                 jstring name_j,
                                                 jstring userAssetId_j) {
    std::string keyStr        = VRO_STRING_STL(key_j);
    std::string anchorStr     = VRO_STRING_STL(anchorId_j);
    std::string sceneAssetStr = VRO_STRING_STL(sceneAssetId_j);
    std::string sceneIdStr    = VRO_STRING_STL(sceneId_j);
    std::string nameStr       = VRO_STRING_STL(name_j);
    std::string userAssetStr  = VRO_STRING_STL(userAssetId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr, sceneAssetStr, sceneIdStr, nameStr, userAssetStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireGeoResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvUpdateGeospatialAnchor(anchorStr, sceneAssetStr, sceneIdStr, nameStr, userAssetStr,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireGeoResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

static void rvFireUploadResult(VRO_WEAK weakObj, std::string keyStr,
                                bool success, std::string assetId, std::string fileUrl, std::string error) {
    VROPlatformDispatchAsyncApplication([weakObj, keyStr, success, assetId, fileUrl, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            return;
        }
        VRO_STRING jKey     = VRO_NEW_STRING(keyStr.c_str());
        VRO_STRING jAssetId = VRO_NEW_STRING(assetId.c_str());
        VRO_STRING jFileUrl = VRO_NEW_STRING(fileUrl.c_str());
        VRO_STRING jErr     = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(localObj, "onRvUploadResult",
            "(Ljava/lang/String;ZLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            jKey, (jboolean)success, jAssetId, jFileUrl, jErr);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
    });
}

VRO_METHOD(void, nativeRvUploadAsset)(VRO_ARGS
                                      VRO_REF(VROARSceneController) arSceneControllerPtr,
                                      jstring key_j,
                                      jstring filePath_j,
                                      jstring assetType_j,
                                      jstring fileName_j,
                                      jstring appUserId_j) {
    std::string keyStr       = VRO_STRING_STL(key_j);
    std::string filePathStr  = VRO_STRING_STL(filePath_j);
    std::string assetTypeStr = VRO_STRING_STL(assetType_j);
    std::string fileNameStr  = VRO_STRING_STL(fileName_j);
    std::string appUserStr   = VRO_STRING_STL(appUserId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, filePathStr, assetTypeStr, fileNameStr, appUserStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireUploadResult(weakObj, keyStr, false, "", "", "AR session not available");
            return;
        }
        arSession->rvUploadAsset(filePathStr, assetTypeStr, fileNameStr, appUserStr,
            [weakObj, keyStr](bool success, std::string assetId, std::string fileUrl, std::string error) {
                rvFireUploadResult(weakObj, keyStr, success, assetId, fileUrl, error);
            });
    });
}

VRO_METHOD(void, nativeRvDeleteGeospatialAnchor)(VRO_ARGS
                                                 VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                 jstring key_j,
                                                 jstring anchorId_j) {
    std::string keyStr    = VRO_STRING_STL(key_j);
    std::string anchorStr = VRO_STRING_STL(anchorId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireGeoResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvDeleteGeospatialAnchor(anchorStr,
            [weakObj, keyStr](bool success, std::string error) {
                rvFireGeoResult(weakObj, keyStr, success, "", error);
            });
    });
}

VRO_METHOD(void, nativeRvListGeospatialAnchors)(VRO_ARGS
                                               VRO_REF(VROARSceneController) arSceneControllerPtr,
                                               jstring key_j,
                                               jint limit, jint offset) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, limit, offset] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireGeoResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvListGeospatialAnchors((int)limit, (int)offset,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireGeoResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

// ── Cloud anchor management JNI ──────────────────────────────────────────────

static void rvFireCloudResult(VRO_WEAK weakObj, std::string keyStr,
                               bool success, std::string jsonData, std::string error) {
    VROPlatformDispatchAsyncApplication([weakObj, keyStr, success, jsonData, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            return;
        }
        VRO_STRING jKey  = VRO_NEW_STRING(keyStr.c_str());
        VRO_STRING jJson = VRO_NEW_STRING(jsonData.c_str());
        VRO_STRING jErr  = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(localObj, "onRvCloudAnchorResult",
            "(Ljava/lang/String;ZLjava/lang/String;Ljava/lang/String;)V",
            jKey, (jboolean)success, jJson, jErr);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
    });
}

// WS-C: separate from rvFireCloudResult() because finishScan() also carries
// the location transform (ARScene.RvFinishScanCallback, 4 args vs 3).
static void rvFireFinishScanResult(VRO_WEAK weakObj, std::string keyStr,
                                    bool success, std::string cloudAnchorId,
                                    std::string locationTransformCsv, std::string error) {
    VROPlatformDispatchAsyncApplication([weakObj, keyStr, success, cloudAnchorId, locationTransformCsv, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            return;
        }
        VRO_STRING jKey  = VRO_NEW_STRING(keyStr.c_str());
        VRO_STRING jId   = VRO_NEW_STRING(cloudAnchorId.c_str());
        VRO_STRING jCsv  = VRO_NEW_STRING(locationTransformCsv.c_str());
        VRO_STRING jErr  = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(localObj, "onRvFinishScanResult",
            "(Ljava/lang/String;ZLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            jKey, (jboolean)success, jId, jCsv, jErr);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
    });
}

static void rvFireScanJson(VRO_WEAK weakObj, std::string keyStr, std::string json) {
    VROPlatformDispatchAsyncApplication([weakObj, keyStr, json] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            return;
        }
        VRO_STRING jKey  = VRO_NEW_STRING(keyStr.c_str());
        VRO_STRING jJson = VRO_NEW_STRING(json.c_str());
        VROPlatformCallHostFunction(localObj, "onRvScanJson",
            "(Ljava/lang/String;Ljava/lang/String;)V", jKey, jJson);
        VRO_DELETE_LOCAL_REF(jKey);
        VRO_DELETE_LOCAL_REF(jJson);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
    });
}

// Both getters answer over the same callback: they are read-only snapshots taken on the render
// thread, and the AR session may not exist yet, which is an answer rather than an error.
static void rvDispatchScanJson(JNIEnv *env, jobject obj,
                               VRO_REF(VROARSceneController) ptr,
                               jstring key_j, bool diagnostics) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, ptr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, diagnostics] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireScanJson(weakObj, keyStr, diagnostics ? "{\"valid\":false}"
                                                        : "{\"available\":false}");
            return;
        }
        arScene->runWhenARSessionReady([weakObj, keyStr, diagnostics](std::shared_ptr<VROARSession> arSession) {
            rvFireScanJson(weakObj, keyStr, diagnostics ? arSession->rvGetScanDiagnosticsJson()
                                                        : arSession->rvGetScanStatusJson());
        });
    });
}

VRO_METHOD(void, nativeRvGetScanStatus)(VRO_ARGS
                                        VRO_REF(VROARSceneController) arSceneControllerPtr,
                                        jstring key_j) {
    rvDispatchScanJson(env, obj, arSceneControllerPtr, key_j, false);
}

VRO_METHOD(void, nativeRvGetScanDiagnostics)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jstring key_j) {
    rvDispatchScanJson(env, obj, arSceneControllerPtr, key_j, true);
}

// Mesh stats ride the same callback as the scan getters. Scene-level, so unlike those it does
// not wait on an AR session: a scene with world mesh off is an answer, not a not-ready.
VRO_METHOD(void, nativeRvGetWorldMeshStats)(VRO_ARGS
                                            VRO_REF(VROARSceneController) arSceneControllerPtr,
                                            jstring key_j) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireScanJson(weakObj, keyStr,
                           "{\"available\":false,\"reason\":\"No AR scene is mounted\"}");
            return;
        }
        if (!arScene->getWorldMesh()) {
            rvFireScanJson(weakObj, keyStr,
                           "{\"available\":false,\"enabled\":false,"
                           "\"reason\":\"World mesh capture is off - set worldMeshEnabled\"}");
            return;
        }
        VROWorldMeshStats stats = arScene->getWorldMeshStats();
        std::ostringstream ss;
        ss << "{\"available\":true"
           << ",\"enabled\":" << (arScene->isWorldMeshEnabled() ? "true" : "false")
           << ",\"vertexCount\":" << stats.vertexCount
           << ",\"triangleCount\":" << stats.triangleCount
           << ",\"averageConfidence\":" << stats.averageConfidence
           << ",\"lastUpdateTimeMs\":" << stats.lastUpdateTimeMs
           << ",\"isStale\":" << (stats.isStale ? "true" : "false")
           << ",\"source\":\"" << VROWorldMeshSourceToString(stats.source) << "\""
           << ",\"accumulated\":" << (stats.accumulated ? "true" : "false")
           << "}";
        rvFireScanJson(weakObj, keyStr, ss.str());
    });
}

VRO_METHOD(void, nativeGetCameraIntrinsics)(VRO_ARGS
                                            VRO_REF(VROARSceneController) arSceneControllerPtr,
                                            jstring key_j) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    if (!arScene) {
        rvFireScanJson(weakObj, keyStr, "{\"success\":false,\"error\":\"No AR scene is mounted\"}");
        return;
    }
    arScene->getCameraIntrinsics([weakObj, keyStr](bool ok, float fx, float fy, float cx, float cy,
                                                   int width, int height) {
        if (!ok) {
            rvFireScanJson(weakObj, keyStr,
                           "{\"success\":false,\"error\":\"No camera frame with intrinsics yet\"}");
            return;
        }
        std::ostringstream ss;
        ss << "{\"success\":true"
           << ",\"fx\":" << fx << ",\"fy\":" << fy
           << ",\"cx\":" << cx << ",\"cy\":" << cy
           << ",\"width\":" << width << ",\"height\":" << height << "}";
        rvFireScanJson(weakObj, keyStr, ss.str());
    });
}

VRO_METHOD(void, nativeSetTorchEnabled)(VRO_ARGS
                                        VRO_REF(VROARSceneController) arSceneControllerPtr,
                                        jstring key_j, VRO_BOOL enabled) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    // ARCore is configured on the renderer thread, between frames.
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, enabled] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> session = arScene ? arScene->getARSession() : nullptr;
        std::string error = "No active AR session";
        bool success = session && session->setTorchEnabled(enabled, &error);
        rvFireScanJson(weakObj, keyStr, success ? std::string("{\"success\":true}")
                                                : "{\"success\":false,\"error\":\"" + error + "\"}");
    });
}

VRO_METHOD(void, nativeSetCameraZoom)(VRO_ARGS
                                      VRO_REF(VROARSceneController) arSceneControllerPtr,
                                      jstring key_j, VRO_FLOAT zoom) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, zoom] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> session = arScene ? arScene->getARSession() : nullptr;
        if (session && session->supportsCameraZoom()) {
            session->setCameraZoom(zoom);
            rvFireScanJson(weakObj, keyStr, "{\"success\":true,\"zoom\":" + std::to_string(session->getCameraZoom()) + "}");
        } else {
            rvFireScanJson(weakObj, keyStr, session ? std::string("{\"success\":false,\"error\":\"This AR session has no camera image to enlarge\"}")
                                                    : std::string("{\"success\":false,\"error\":\"No active AR session\"}"));
        }
    });
}

VRO_METHOD(void, nativeRvStartScan)(VRO_ARGS
                                    VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) return;
        arScene->runWhenARSessionReady([](std::shared_ptr<VROARSession> arSession) {
            arSession->rvStartScan();
        });
    });
}

VRO_METHOD(void, nativeRvCancelOperations)(VRO_ARGS
                                           VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) return;
        // Not runWhenARSessionReady: with no session yet there is nothing to cancel, and a
        // queued cancel would fire into whatever the next session starts.
        std::shared_ptr<VROARSession> arSession = arScene->getARSession();
        if (arSession) arSession->rvCancelOperations();
    });
}

VRO_METHOD(void, nativeRvFinishScan)(VRO_ARGS
                                     VRO_REF(VROARSceneController) arSceneControllerPtr,
                                     jstring key_j, jint ttlDays) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, ttlDays] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireFinishScanResult(weakObj, keyStr, false, "", "", "AR scene is gone");
            return;
        }
        arScene->runWhenARSessionReady([weakObj, keyStr, ttlDays](std::shared_ptr<VROARSession> arSession) {
            arSession->rvFinishScan((int)ttlDays,
                [weakObj, keyStr](bool success, std::string cloudAnchorId,
                                  std::string locationTransformCsv, std::string error) {
                    rvFireFinishScanResult(weakObj, keyStr, success, cloudAnchorId, locationTransformCsv, error);
                });
        });
    });
}

// ── Continuous VPS map localisation ─────────────────────────────────────────
// Reuses rvFireScanJson/the "onRvScanJson" Java callback already wired for
// the scan/mesh-stats getters above — a caller polling this JSON gets the
// same shape (key, json) those already resolve with.

VRO_METHOD(void, nativeRvLoadVPSMap)(VRO_ARGS
                                     VRO_REF(VROARSceneController) arSceneControllerPtr,
                                     jstring key_j, jbyteArray rvmapBytes_j) {
    std::string keyStr = VRO_STRING_STL(key_j);
    jsize len = env->GetArrayLength(rvmapBytes_j);
    std::string rvmapBytes((size_t)len, '\0');
    if (len > 0) {
        env->GetByteArrayRegion(rvmapBytes_j, 0, len,
                                 reinterpret_cast<jbyte*>(&rvmapBytes[0]));
    }

    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, rvmapBytes] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireScanJson(weakObj, keyStr, "{\"success\":false}");
            return;
        }
        arScene->runWhenARSessionReady(
            [weakObj, keyStr, rvmapBytes](std::shared_ptr<VROARSession> arSession) {
                bool ok = arSession->rvLoadVPSMap(rvmapBytes);
                rvFireScanJson(weakObj, keyStr, ok ? "{\"success\":true}" : "{\"success\":false}");
            });
    });
}

VRO_METHOD(void, nativeRvUnloadVPSMap)(VRO_ARGS
                                       VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) return;
        // Queued like the load, so a load queued before the session exists
        // cannot apply after a later unload.
        arScene->runWhenARSessionReady([](std::shared_ptr<VROARSession> arSession) {
            arSession->rvUnloadVPSMap();
        });
    });
}

// VPS server mode: the backend localises frames, the fuser runs without a map.
// Queued like the load and unload, so the three apply in the order they were made.
VRO_METHOD(void, nativeRvStartVPSServerSession)(VRO_ARGS
                                                VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                jstring key_j) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireScanJson(weakObj, keyStr, "{\"success\":false}");
            return;
        }
        arScene->runWhenARSessionReady([weakObj, keyStr](std::shared_ptr<VROARSession> arSession) {
            bool ok = arSession->rvStartVPSServerSession();
            rvFireScanJson(weakObj, keyStr, ok ? "{\"success\":true}" : "{\"success\":false}");
        });
    });
}

VRO_METHOD(void, nativeRvStopVPSServerSession)(VRO_ARGS
                                               VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) return;
        arScene->runWhenARSessionReady([](std::shared_ptr<VROARSession> arSession) {
            arSession->rvStopVPSServerSession();
        });
    });
}

// worldFromCamera: column-major, as onVPSQueryFrame handed it out. mapFromCamera:
// row-major, as the backend answers it (OpenCV camera axes).
VRO_METHOD(void, nativeRvReportVPSServerFix)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jstring key_j, jfloatArray worldFromCamera_j,
                                             jfloatArray mapFromCamera_j, jint inliers) {
    std::string keyStr = VRO_STRING_STL(key_j);
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    if (env->GetArrayLength(worldFromCamera_j) != 16 || env->GetArrayLength(mapFromCamera_j) != 16) {
        rvFireScanJson(weakObj, keyStr, "{\"success\":false}");
        return;
    }
    float wc[16], mcRow[16], mc[16];
    env->GetFloatArrayRegion(worldFromCamera_j, 0, 16, wc);
    env->GetFloatArrayRegion(mapFromCamera_j, 0, 16, mcRow);
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            mc[c * 4 + r] = mcRow[r * 4 + c];
        }
    }
    VROMatrix4f T_world_cam(wc), T_map_cam(mc);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, T_world_cam, T_map_cam, inliers] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireScanJson(weakObj, keyStr, "{\"success\":false}");
            return;
        }
        arScene->runWhenARSessionReady(
            [weakObj, keyStr, T_world_cam, T_map_cam, inliers](std::shared_ptr<VROARSession> arSession) {
                bool ok = arSession->rvReportVPSServerFix(T_world_cam, T_map_cam, (int)inliers);
                rvFireScanJson(weakObj, keyStr, ok ? "{\"success\":true}" : "{\"success\":false}");
            });
    });
}

// Pollable stand-in for an onLocalized event — see rvGetScanStatusJson()'s
// own reasoning above for why this crosses as JSON rather than a callback
// carrying the native RVCCACloudAnchorProvider/VROVPSLocalizer types.
VRO_METHOD(void, nativeRvGetVPSLocalization)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jstring key_j) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireScanJson(weakObj, keyStr, "{\"available\":false}");
            return;
        }
        arScene->runWhenARSessionReady([weakObj, keyStr](std::shared_ptr<VROARSession> arSession) {
            rvFireScanJson(weakObj, keyStr, arSession->rvGetVPSLocalizationJson());
        });
    });
}

// Shared coordinate frames (CL-H). The result shape matches finishScan's
// exactly — success, an id, a transform CSV, an error — so the same Java
// callback and the same JS plumbing carry both, and a frame source does not
// care which produced it.
static void rvFireSharedFrameResult(VRO_WEAK weakObj, std::string keyStr,
                                     bool success, std::string frameId,
                                     std::string transformCsv, std::string error) {
    VROPlatformDispatchAsyncApplication([weakObj, keyStr, success, frameId, transformCsv, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
            return;
        }
        VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
        VRO_STRING jId  = VRO_NEW_STRING(frameId.c_str());
        VRO_STRING jCsv = VRO_NEW_STRING(transformCsv.c_str());
        VRO_STRING jErr = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(localObj, "onRvSharedFrameResult",
            "(Ljava/lang/String;ZLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            jKey, (jboolean)success, jId, jCsv, jErr);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
    });
}

// `joining` picks create vs join rather than two near-identical natives: the
// dispatch, session lookup and failure path are the whole body otherwise.
static void rvSharedFrameOp(VRO_ENV env, VRO_OBJECT obj,
                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                             jstring key_j, jstring groupId_j, bool joining) {
    std::string keyStr   = VRO_STRING_STL(key_j);
    std::string groupStr = VRO_STRING_STL(groupId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);

    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, groupStr, joining] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (!arScene) {
            rvFireSharedFrameResult(weakObj, keyStr, false, "", "", "AR scene is gone");
            return;
        }
        arScene->runWhenARSessionReady([weakObj, keyStr, groupStr, joining](std::shared_ptr<VROARSession> arSession) {
            auto cb = [weakObj, keyStr](bool success, std::string frameId,
                                         std::string csv, std::string error) {
                rvFireSharedFrameResult(weakObj, keyStr, success, frameId, csv, error);
            };
            if (joining) arSession->rvJoinSharedFrame(groupStr, cb);
            else         arSession->rvCreateSharedFrame(groupStr, cb);
        });
    });
}

VRO_METHOD(void, nativeRvCreateSharedFrame)(VRO_ARGS
                                            VRO_REF(VROARSceneController) arSceneControllerPtr,
                                            jstring key_j, jstring groupId_j) {
    rvSharedFrameOp(env, obj, arSceneControllerPtr, key_j, groupId_j, false);
}

VRO_METHOD(void, nativeRvJoinSharedFrame)(VRO_ARGS
                                          VRO_REF(VROARSceneController) arSceneControllerPtr,
                                          jstring key_j, jstring groupId_j) {
    rvSharedFrameOp(env, obj, arSceneControllerPtr, key_j, groupId_j, true);
}

VRO_METHOD(void, nativeRvGetCloudAnchor)(VRO_ARGS
                                         VRO_REF(VROARSceneController) arSceneControllerPtr,
                                         jstring key_j, jstring anchorId_j) {
    std::string keyStr    = VRO_STRING_STL(key_j);
    std::string anchorStr = VRO_STRING_STL(anchorId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvGetCloudAnchor(anchorStr,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvListCloudAnchors)(VRO_ARGS
                                           VRO_REF(VROARSceneController) arSceneControllerPtr,
                                           jstring key_j,
                                           jint limit, jint offset) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, limit, offset] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvListCloudAnchors((int)limit, (int)offset,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvUpdateCloudAnchor)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jstring key_j,
                                             jstring anchorId_j,
                                             jstring name_j,
                                             jstring description_j,
                                             jboolean isPublic) {
    std::string keyStr      = VRO_STRING_STL(key_j);
    std::string anchorStr   = VRO_STRING_STL(anchorId_j);
    std::string nameStr     = VRO_STRING_STL(name_j);
    std::string descStr     = VRO_STRING_STL(description_j);
    bool isPublicBool       = (bool)isPublic;
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr, nameStr, descStr, isPublicBool] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvUpdateCloudAnchor(anchorStr, nameStr, descStr, isPublicBool,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvDeleteCloudAnchor)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             jstring key_j, jstring anchorId_j) {
    std::string keyStr    = VRO_STRING_STL(key_j);
    std::string anchorStr = VRO_STRING_STL(anchorId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvDeleteCloudAnchor(anchorStr,
            [weakObj, keyStr](bool success, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, "", error);
            });
    });
}

VRO_METHOD(void, nativeRvFindNearbyCloudAnchors)(VRO_ARGS
                                                  VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                  jstring key_j,
                                                  jdouble lat, jdouble lng,
                                                  jdouble radius, jint limit) {
    std::string keyStr = VRO_STRING_STL(key_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, lat, lng, radius, limit] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvFindNearbyCloudAnchors(lat, lng, radius, (int)limit,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvAttachAssetToCloudAnchor)(VRO_ARGS
                                                    VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                    jstring key_j,
                                                    jstring anchorId_j,
                                                    jstring fileUrl_j,
                                                    jlong fileSize,
                                                    jstring name_j,
                                                    jstring assetType_j,
                                                    jstring externalUserId_j) {
    std::string keyStr       = VRO_STRING_STL(key_j);
    std::string anchorStr    = VRO_STRING_STL(anchorId_j);
    std::string fileUrlStr   = VRO_STRING_STL(fileUrl_j);
    std::string nameStr      = VRO_STRING_STL(name_j);
    std::string assetTypeStr = VRO_STRING_STL(assetType_j);
    std::string extUserStr   = VRO_STRING_STL(externalUserId_j);
    int64_t fileSizeVal      = (int64_t)fileSize;
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr, fileUrlStr, fileSizeVal,
                                      nameStr, assetTypeStr, extUserStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvAttachAssetToCloudAnchor(anchorStr, fileUrlStr, fileSizeVal,
            nameStr, assetTypeStr, extUserStr,
            [weakObj, keyStr](bool success, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, "", error);
            });
    });
}

VRO_METHOD(void, nativeRvRemoveAssetFromCloudAnchor)(VRO_ARGS
                                                      VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                      jstring key_j,
                                                      jstring anchorId_j,
                                                      jstring assetId_j) {
    std::string keyStr    = VRO_STRING_STL(key_j);
    std::string anchorStr = VRO_STRING_STL(anchorId_j);
    std::string assetStr  = VRO_STRING_STL(assetId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr, assetStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvRemoveAssetFromCloudAnchor(anchorStr, assetStr,
            [weakObj, keyStr](bool success, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, "", error);
            });
    });
}

VRO_METHOD(void, nativeRvTrackCloudAnchorResolution)(VRO_ARGS
                                                      VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                      jstring key_j,
                                                      jstring anchorId_j,
                                                      jboolean success,
                                                      jdouble confidence,
                                                      jint matchCount,
                                                      jint inlierCount,
                                                      jint processingTimeMs,
                                                      jstring platform_j,
                                                      jstring externalUserId_j) {
    std::string keyStr          = VRO_STRING_STL(key_j);
    std::string anchorStr       = VRO_STRING_STL(anchorId_j);
    std::string platformStr     = VRO_STRING_STL(platform_j);
    std::string extUserStr      = VRO_STRING_STL(externalUserId_j);
    bool successBool            = (bool)success;
    double confidenceVal        = (double)confidence;
    int matchCountVal           = (int)matchCount;
    int inlierCountVal          = (int)inlierCount;
    int processingTimeMsVal     = (int)processingTimeMs;
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, anchorStr, successBool, confidenceVal,
                                      matchCountVal, inlierCountVal, processingTimeMsVal,
                                      platformStr, extUserStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvTrackCloudAnchorResolution(anchorStr, successBool, confidenceVal,
            matchCountVal, inlierCountVal, processingTimeMsVal, platformStr, extUserStr,
            [weakObj, keyStr](bool ok, std::string error) {
                rvFireCloudResult(weakObj, keyStr, ok, "", error);
            });
    });
}

VRO_METHOD(void, nativeRvGetSceneAssets)(VRO_ARGS
                                         VRO_REF(VROARSceneController) arSceneControllerPtr,
                                         jstring key_j,
                                         jstring sceneId_j) {
    std::string keyStr     = VRO_STRING_STL(key_j);
    std::string sceneIdStr = VRO_STRING_STL(sceneId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, sceneIdStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvGetSceneAssets(sceneIdStr,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvGetProject)(VRO_ARGS
                                      VRO_REF(VROARSceneController) arSceneControllerPtr,
                                      jstring key_j,
                                      jstring projectId_j) {
    std::string keyStr       = VRO_STRING_STL(key_j);
    std::string projectIdStr = VRO_STRING_STL(projectId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, projectIdStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvGetProject(projectIdStr,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeRvGetScene)(VRO_ARGS
                                    VRO_REF(VROARSceneController) arSceneControllerPtr,
                                    jstring key_j,
                                    jstring sceneId_j) {
    std::string keyStr     = VRO_STRING_STL(key_j);
    std::string sceneIdStr = VRO_STRING_STL(sceneId_j);
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
        VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    VROPlatformDispatchAsyncRenderer([arScene_w, weakObj, keyStr, sceneIdStr] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARSession> arSession = arScene ? arScene->getARSession() : nullptr;
        if (!arSession) {
            rvFireCloudResult(weakObj, keyStr, false, "", "AR session not available");
            return;
        }
        arSession->rvGetScene(sceneIdStr,
            [weakObj, keyStr](bool success, std::string jsonData, std::string error) {
                rvFireCloudResult(weakObj, keyStr, success, jsonData, error);
            });
    });
}

VRO_METHOD(void, nativeResetPointCloudSurface)(VRO_ARGS
                                               VRO_REF(VROARSceneController) arSceneControllerPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();

        if (arScene) {
            arScene->resetPointCloudSurface();
        }
    });
}

VRO_METHOD(void, nativeSetPointCloudSurface)(VRO_ARGS
                                             VRO_REF(VROARSceneController) arSceneControllerPtr,
                                             VRO_REF(VROSurface) pointCloudSurface) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::weak_ptr<VROSurface> surface_w = VRO_REF_GET(VROSurface, pointCloudSurface);
    VROPlatformDispatchAsyncRenderer([arScene_w, surface_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROSurface> surface = surface_w.lock();

        if (arScene && surface) {
            arScene->setPointCloudSurface(surface);
        }
    });
}

VRO_METHOD(void, nativeSetPointCloudSurfaceScale)(VRO_ARGS
                                                  VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                  VRO_FLOAT scaleX, VRO_FLOAT scaleY, VRO_FLOAT scaleZ) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w, scaleX, scaleY, scaleZ] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();

        if (arScene) {
            arScene->setPointCloudSurfaceScale({scaleX, scaleY, scaleZ});
        }
    });
}

VRO_METHOD(void, nativeSetPointCloudMaxPoints)(VRO_ARGS
                                               VRO_REF(VROARSceneController) arSceneControllerPtr,
                                               VRO_INT maxPoints) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    VROPlatformDispatchAsyncRenderer([arScene_w, maxPoints] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();

        if (arScene) {
            arScene->setPointCloudMaxPoints(maxPoints);
        }
    });
}

VRO_METHOD(void, nativeSetAnchorDetectionTypes)(VRO_ARGS
                                                VRO_REF(VROARSceneController) sceneRef,
                                                VRO_STRING_ARRAY typeStrArray) {
    // DEBUG LOGGING - START
    pinfo("=== JNI setAnchorDetectionTypes called ===");
    // DEBUG LOGGING - END

    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneRef)->getScene());
    std::set<VROAnchorDetection> types;

    int stringCount = VRO_ARRAY_LENGTH(typeStrArray);
    pinfo("  String count: %d", stringCount); // DEBUG

    for (int i = 0; i < stringCount; i++) {
        std::string typeString = VRO_STRING_STL(VRO_STRING_ARRAY_GET(typeStrArray, i));
        pinfo("  String[%d]: %s", i, typeString.c_str()); // DEBUG

        if (VROStringUtil::strcmpinsensitive(typeString, "PlanesHorizontal")) {
            pinfo("    -> Matched PlanesHorizontal"); // DEBUG
            types.insert(VROAnchorDetection::PlanesHorizontal);
        } else if (VROStringUtil::strcmpinsensitive(typeString, "PlanesVertical")) {
            pinfo("    -> Matched PlanesVertical"); // DEBUG
            types.insert(VROAnchorDetection::PlanesVertical);
        } else {
            pwarn("    -> NO MATCH for: %s", typeString.c_str()); // DEBUG
        }
    }

    pinfo("  Final types set size: %d", (int)types.size()); // DEBUG

    VROPlatformDispatchAsyncRenderer([arScene_w, types] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        if (arScene) {
            arScene->setAnchorDetectionTypes(types);
        } else {
            pwarn("  ARScene was null when trying to set detection types!"); // DEBUG
        }
    });

}

VRO_METHOD(void, nativeAddARNode)(VRO_ARGS
                                  VRO_REF(VROARSceneController) scene_j,
                                  VRO_REF(VROARDeclarativeNode) node_j) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, scene_j)->getScene());
    std::weak_ptr<VROARDeclarativeNode> node_w = VRO_REF_GET(VROARDeclarativeNode, node_j);

    VROPlatformDispatchAsyncRenderer([node_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARDeclarativeNode> node = node_w.lock();

        if (arScene && node) {
            arScene->getDeclarativeSession()->addARNode(node);
        }
    });
}

VRO_METHOD(void, nativeUpdateARNode)(VRO_ARGS
                                     VRO_REF(VROARSceneController) scene_j,
                                     VRO_REF(VROARDeclarativeNode) node_j) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, scene_j)->getScene());
    std::weak_ptr<VROARDeclarativeNode> node_w = VRO_REF_GET(VROARDeclarativeNode, node_j);

    VROPlatformDispatchAsyncRenderer([node_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARDeclarativeNode> node = node_w.lock();

        if (arScene && node) {
            arScene->getDeclarativeSession()->updateARNode(node);
        }
    });
}

VRO_METHOD(void, nativeRemoveARNode)(VRO_ARGS
                                     VRO_REF(VROARSceneController) arSceneControllerPtr,
                                     VRO_REF(VROARDeclarativeNode) arPlanePtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::weak_ptr<VROARDeclarativeNode> arPlane_w = VRO_REF_GET(VROARDeclarativeNode, arPlanePtr);

    VROPlatformDispatchAsyncRenderer([arPlane_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARDeclarativeNode> node = arPlane_w.lock();

        if (arScene && node) {
            arScene->getDeclarativeSession()->removeARNode(node);
        }
    });
}

VRO_METHOD(void, nativeLoadARImageDatabase)(VRO_ARGS
                                          VRO_REF(VROARSceneController) arSceneControllerPtr,
                                          VRO_STRING uri,
                                          VRO_BOOL useImperative) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());

    std::string sUri = VRO_STRING_STL(uri);

    std::shared_ptr<ARImageDatabaseLoaderDelegate> delegateRef = std::make_shared<ARImageDatabaseLoaderDelegate>(obj, env);
    std::function<void(bool success, std::string errorMessage)> onFinish = [delegateRef] (bool success, std::string errorMessage) {
        if (success) {
            delegateRef->loadSuccess();
        } else {
            delegateRef->loadFailure(errorMessage);
        }
    };

    VROPlatformDispatchAsyncBackground([arScene_w, sUri, useImperative, onFinish] {
        bool isTemp, success;
        std::string pathToFile = VROModelIOUtil::retrieveResource(sUri, VROResourceType::URL, &isTemp, &success);
        if (success) {
            onFinish(true, "");
        } else {
            onFinish(false, "[Viro] Failed to download image database");
        }

        std::string databaseAsString = VROPlatformLoadFileAsString(pathToFile);

        VROPlatformDispatchAsyncRenderer([arScene_w, databaseAsString, useImperative] {
            std::shared_ptr<VROARScene> arScene = arScene_w.lock();
            if (arScene) {
                uint8_t *data = const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(&databaseAsString.front()));
                std::shared_ptr<VROARImageDatabase> imageDatabase =
                        std::make_shared<VROARImageDatabase>(data, databaseAsString.size());
                if (useImperative) {
                    arScene->getImperativeSession()->loadARImageDatabase(imageDatabase);
                } else {
                    arScene->getDeclarativeSession()->loadARImageDatabase(imageDatabase);
                }
            }
        });

        VROPlatformDeleteFile(pathToFile);
    });
}

VRO_METHOD(void, nativeUnloadARImageDatabase)(VRO_ARGS
                                              VRO_REF(VROARSceneController) arSceneControllerPtr,
                                              VRO_BOOL useImperative) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());

    VROPlatformDispatchAsyncRenderer([arScene_w, useImperative] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();

        if (arScene) {
            if (useImperative) {
                arScene->getImperativeSession()->unloadARImageDatabase();
            } else {
                arScene->getDeclarativeSession()->unloadARImageDatabase();
            }
        }
    });
}


VRO_METHOD(void, nativeAddARImageTarget)(VRO_ARGS
                                         VRO_REF(VROARSceneController) arSceneControllerPtr,
                                         VRO_REF(VROARImageTarget) arImageTargetPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::weak_ptr<VROARImageTarget> arImageTarget_w = VRO_REF_GET(VROARImageTarget, arImageTargetPtr);

    VROPlatformDispatchAsyncRenderer([arImageTarget_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARImageTarget> arImageTarget = arImageTarget_w.lock();

        if (arScene && arImageTarget) {
            arScene->getImperativeSession()->addARImageTarget(arImageTarget);
        }
    });
}

VRO_METHOD(void, nativeRemoveARImageTarget)(VRO_ARGS
                                            VRO_REF(VROARSceneController) arSceneControllerPtr,
                                            VRO_REF(VROARImageTarget) arImageTargetPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::weak_ptr<VROARImageTarget> arImageTarget_w = VRO_REF_GET(VROARImageTarget, arImageTargetPtr);

    VROPlatformDispatchAsyncRenderer([arImageTarget_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARImageTarget> arImageTarget = arImageTarget_w.lock();

        if (arScene && arImageTarget) {
            arScene->getImperativeSession()->removeARImageTarget(arImageTarget);
        }
    });
}

VRO_METHOD(void, nativeAddARImageTargetDeclarative)(VRO_ARGS
                                                    VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                    VRO_REF(VROARImageTarget) arImageTargetPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::weak_ptr<VROARImageTarget> arImageTarget_w = VRO_REF_GET(VROARImageTarget, arImageTargetPtr);

    VROPlatformDispatchAsyncRenderer([arImageTarget_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARImageTarget> arImageTarget = arImageTarget_w.lock();

        if (arScene && arImageTarget) {
            arScene->getDeclarativeSession()->addARImageTarget(arImageTarget);
        }
    });
}

VRO_METHOD(void, nativeRemoveARImageTargetDeclarative)(VRO_ARGS
                                                       VRO_REF(VROARSceneController) arSceneControllerPtr,
                                                       VRO_REF(VROARImageTarget) arImageTargetPtr) {
    std::weak_ptr<VROARScene> arScene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, arSceneControllerPtr)->getScene());
    std::weak_ptr<VROARImageTarget> arImageTarget_w = VRO_REF_GET(VROARImageTarget, arImageTargetPtr);

    VROPlatformDispatchAsyncRenderer([arImageTarget_w, arScene_w] {
        std::shared_ptr<VROARScene> arScene = arScene_w.lock();
        std::shared_ptr<VROARImageTarget> arImageTarget = arImageTarget_w.lock();

        if (arScene && arImageTarget) {
            arScene->getDeclarativeSession()->removeARImageTarget(arImageTarget);
        }
    });
}

VRO_METHOD(VRO_FLOAT, nativeGetAmbientLightIntensity)(VRO_ARGS
                                                      VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    return scene->getAmbientLightIntensity();
}

VRO_METHOD(VRO_FLOAT_ARRAY, nativeGetAmbientLightColor)(VRO_ARGS
                                                        VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    return ARUtilsCreateFloatArrayFromVector3f(scene->getAmbientLightColor());
}

VRO_METHOD(VRO_REF(VROARNode), nativeCreateAnchoredNode)(VRO_ARGS
                                                         VRO_REF(VROARSceneController) sceneController_j,
                                                         float posX, float posY, float posZ,
                                                         float quatX, float quatY, float quatZ, float quatW) {

    // Defense-in-depth against a use-after-free: if the AR scene was torn down
    // while a Java-side anchor retry was still queued, the scene controller's
    // native ref is zeroed (Scene.dispose() sets mNativeRef = 0). VRO_REF_GET
    // would reinterpret_cast that stale/zero jlong and deref it -> SIGSEGV in
    // nativeCreateAnchoredNode. Bail to a null ARNode instead; the Java
    // AnchorAttempt already treats a null result as "anchoring failed" and
    // simply floats the node. The primary fix lives in VRTNode.AnchorAttempt
    // (guards the parent scene before this call); this hardens the native side
    // against any other stale caller.
    if (VRO_REF_NULL(sceneController_j)) {
        return 0;
    }
    std::shared_ptr<VROARSceneController> sceneController = VRO_REF_GET(VROARSceneController, sceneController_j);
    if (!sceneController) {
        return 0;
    }
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(sceneController->getScene());
    if (!scene) {
        return 0;
    }

    std::shared_ptr<VROARNode> node = std::make_shared<VROARNode>();

    // Set the position and rotation of the ARNode so this data can be accessed
    // immediately from the application (UI) thread. This node is added to the root
    // node so we can compute its transforms with identity parent matrices.
    node->setPositionAtomic({ posX, posY, posZ });
    node->setRotationAtomic({ quatX, quatY, quatZ, quatW });
    node->computeTransformsAtomic({}, {});

    // Acquire the anchor from the session. If tracking is limited then this can
    // fail, in which case we return null.
    std::shared_ptr<VROARSessionARCore> session = std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession());
    // Manual world anchors are an ARCore-only feature. On other backends (e.g.
    // OpenXR / Quest) there is no arcore::Session — return null so the Java
    // AnchorAttempt simply places the node at its world position (inside-out
    // 6DoF tracking keeps it stable) instead of dereferencing a null session.
    if (!session || !session->getSessionInternal()) {
        return 0;
    }
    arcore::Pose *pose = session->getSessionInternal()->createPose(posX, posY, posZ,
                                                                   quatX, quatY, quatZ, quatW);
    std::shared_ptr<arcore::Anchor> anchor_arc = std::shared_ptr<arcore::Anchor>(
            session->getSessionInternal()->acquireNewAnchor(pose));
    delete (pose);

    if (anchor_arc) {
        // Create a Viro|ARCore anchor
        std::string key = VROStringUtil::toString64(anchor_arc->getId());
        std::shared_ptr<VROARAnchorARCore> anchor = std::make_shared<VROARAnchorARCore>(key, anchor_arc, nullptr, session);
        node->setAnchor(anchor);

        std::weak_ptr<VROARSessionARCore> session_w = session;
        VROPlatformDispatchAsyncRenderer([node, anchor, session_w] {
            std::shared_ptr<VROARSessionARCore> session_s = session_w.lock();
            if (!session_s) {
                return;
            }

            // Set the node *after* the sync so that the anchor has the latest transforms to pass to the node
            anchor->sync();
            anchor->setARNode(node);

            // Add the anchor to the session so all updates are propagated to Viro
            session_s->addAnchor(anchor);
        });
        return VRO_REF_NEW(VROARNode, node);
    } else {
        pinfo("Failed to acquire anchor from world position: no anchored node will be created");
        return 0;
    }
}

// Cloud anchor completions cross back to Java on the application thread. The
// host and resolve paths each fail from several places, hence one helper per
// Java method.
static void jniFireHostFailure(VRO_WEAK obj_w, std::string anchorId, std::string error) {
    VROPlatformDispatchAsyncApplication([obj_w, anchorId, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT obj_j = VRO_NEW_LOCAL_REF(obj_w);
        if (VRO_IS_OBJECT_NULL(obj_j)) {
            VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
            return;
        }
        VRO_STRING anchorId_j = VRO_NEW_STRING(anchorId.c_str());
        VRO_STRING error_j = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(obj_j, "onHostFailure",
                                    "(Ljava/lang/String;Ljava/lang/String;)V",
                                    anchorId_j, error_j);
        VRO_DELETE_LOCAL_REF(anchorId_j);
        VRO_DELETE_LOCAL_REF(error_j);
        VRO_DELETE_LOCAL_REF(obj_j);
        VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
    });
}

static void jniFireResolveFailure(VRO_WEAK obj_w, std::string cloudAnchorId, std::string error) {
    VROPlatformDispatchAsyncApplication([obj_w, cloudAnchorId, error] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT obj_j = VRO_NEW_LOCAL_REF(obj_w);
        if (VRO_IS_OBJECT_NULL(obj_j)) {
            VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
            return;
        }
        VRO_STRING cloudAnchorId_j = VRO_NEW_STRING(cloudAnchorId.c_str());
        VRO_STRING error_j = VRO_NEW_STRING(error.c_str());
        VROPlatformCallHostFunction(obj_j, "onResolveFailure",
                                    "(Ljava/lang/String;Ljava/lang/String;)V",
                                    cloudAnchorId_j, error_j);
        VRO_DELETE_LOCAL_REF(cloudAnchorId_j);
        VRO_DELETE_LOCAL_REF(error_j);
        VRO_DELETE_LOCAL_REF(obj_j);
        VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
    });
}

VRO_METHOD(void, nativeHostCloudAnchor)(VRO_ARGS
                                        VRO_REF(VROARSceneController) sceneController_j,
                                        VRO_STRING anchorId_j,
                                        VRO_INT ttlDays_j) {
    VRO_METHOD_PREAMBLE;

    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    std::string localAnchorId = VRO_STRING_STL(anchorId_j);
    int ttlDays = ttlDays_j;
    VRO_WEAK obj_w = VRO_NEW_WEAK_GLOBAL_REF(obj);

    VROPlatformDispatchAsyncRenderer([obj_w, localAnchorId, ttlDays, scene_w] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) {
            jniFireHostFailure(obj_w, localAnchorId, "AR scene is gone");
            return;
        }
        scene->runWhenARSessionReady([obj_w, localAnchorId, ttlDays](std::shared_ptr<VROARSession> arSession) {
            std::shared_ptr<VROARSessionARCore> session = std::dynamic_pointer_cast<VROARSessionARCore>(arSession);
            if (!session) {
                jniFireHostFailure(obj_w, localAnchorId, "Cloud anchors need an ARCore session");
                return;
            }

            std::shared_ptr<VROARAnchor> anchor = session->getAnchorWithId(localAnchorId);
            if (!anchor) {
                jniFireHostFailure(obj_w, localAnchorId, "Anchor not found in session");
                return;
            }
            // Capture the original anchor to access its ARNode later if needed
            std::weak_ptr<VROARAnchor> originalAnchor_w = anchor;
            session->hostCloudAnchor(anchor, ttlDays,
               [obj_w, localAnchorId, originalAnchor_w](std::shared_ptr<VROARAnchor> cloudAnchor) {
                   VROPlatformDispatchAsyncApplication([obj_w, localAnchorId, cloudAnchor, originalAnchor_w] {
                       // Success callback
                       VRO_ENV env = VROPlatformGetJNIEnv();

                       VRO_OBJECT obj_j = VRO_NEW_LOCAL_REF(obj_w);
                       if (VRO_IS_OBJECT_NULL(obj_j)) {
                           VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
                           return;
                       }

                       VRO_STRING localAnchorId_j = VRO_NEW_STRING(localAnchorId.c_str());
                       VRO_OBJECT anchor_j = ARUtilsCreateJavaARAnchorFromAnchor(cloudAnchor);

                       // Get the nodeId - cloud anchor may not have ARNode if original was a plane anchor
                       int nodeId = 0;
                       if (cloudAnchor->getARNode()) {
                           nodeId = cloudAnchor->getARNode()->getUniqueID();
                       } else {
                           // Try to get from original anchor
                           std::shared_ptr<VROARAnchor> originalAnchor = originalAnchor_w.lock();
                           if (originalAnchor && originalAnchor->getARNode()) {
                               nodeId = originalAnchor->getARNode()->getUniqueID();
                           }
                       }

                       VROPlatformCallHostFunction(obj_j, "onHostSuccess",
                                                   "(Ljava/lang/String;Lcom/viro/core/ARAnchor;I)V",
                                                   localAnchorId_j, anchor_j, nodeId);

                       VRO_DELETE_LOCAL_REF(obj_j);
                       VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
                   });
               },
               [obj_w, localAnchorId](std::string error) {
                   jniFireHostFailure(obj_w, localAnchorId, error);
               });
        });
    });
}

// AR Session Recording API (see VROARSession.h / VROARSessionARCore.h). Unlike
// hostCloudAnchor's callbacks, which fire once, onRecordingFrame fires every
// frame for the lifetime of the recording — so the Java object reference the
// native side holds (VROARSessionARCore::_recordingJavaCallback) is a
// persistent global ref set once here, not a short-lived weak ref threaded
// through a single completion. Video/IMU/sidecar I/O all live in Java
// (com.viro.core.internal.ARSessionRecorder, owned by ARScene) — see
// VROARSessionARCore::recordFrameForRecording()'s header comment for why.
VRO_METHOD(void, nativeStartRecording)(VRO_ARGS
                                       VRO_REF(VROARSceneController) sceneController_j,
                                       VRO_STRING outputDir_j,
                                       VRO_BOOL depth,
                                       VRO_DOUBLE maxExposureSeconds,
                                       VRO_BOOL torch) {
    VRO_METHOD_PREAMBLE;

    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::string outputDir = VRO_STRING_STL(outputDir_j);
    VRO_WEAK obj_w = VRO_NEW_WEAK_GLOBAL_REF(obj);

    VROPlatformDispatchAsyncRenderer([obj_w, outputDir, depth, maxExposureSeconds, torch, scene_w] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT obj_j = VRO_NEW_LOCAL_REF(obj_w);
        if (VRO_IS_OBJECT_NULL(obj_j)) {
            VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
            return;
        }

        std::shared_ptr<VROARScene> scene = scene_w.lock();
        std::shared_ptr<VROARSessionARCore> session = scene ?
            std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession()) : nullptr;
        if (!session) {
            VRO_STRING error_j = VRO_NEW_STRING("No active AR session");
            VROPlatformCallHostFunction(obj_j, "onRecordingStartFailure", "(Ljava/lang/String;)V", error_j);
            VRO_DELETE_LOCAL_REF(error_j);
            VRO_DELETE_LOCAL_REF(obj_j);
            VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
            return;
        }

        // Persistent global ref for the lifetime of the recording — released
        // by stopRecording()/setRecordingJavaCallback(nullptr), not here.
        session->setRecordingJavaCallback(obj_j);

        VROARRecordingConfig config;
        config.outputDir = outputDir;
        config.depth = depth;
        config.maxExposureSeconds = maxExposureSeconds;
        config.torch = torch;
        session->startRecording(config,
            [obj_w, session] {
                VRO_ENV env = VROPlatformGetJNIEnv();
                VRO_OBJECT obj_j2 = VRO_NEW_LOCAL_REF(obj_w);
                if (!VRO_IS_OBJECT_NULL(obj_j2)) {
                    int width = 0, height = 0;
                    session->getRecordingImageSize(&width, &height);
                    VROPlatformCallHostFunction(obj_j2, "onRecordingStartSuccess", "(ZII)V",
                                                (jboolean) session->isRecordingDepth(),
                                                (jint) width, (jint) height);
                    VRO_DELETE_LOCAL_REF(obj_j2);
                }
                VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
            },
            [obj_w](std::string error) {
                VRO_ENV env = VROPlatformGetJNIEnv();
                VRO_OBJECT obj_j2 = VRO_NEW_LOCAL_REF(obj_w);
                if (!VRO_IS_OBJECT_NULL(obj_j2)) {
                    VRO_STRING error_j = VRO_NEW_STRING(error.c_str());
                    VROPlatformCallHostFunction(obj_j2, "onRecordingStartFailure", "(Ljava/lang/String;)V", error_j);
                    VRO_DELETE_LOCAL_REF(error_j);
                    VRO_DELETE_LOCAL_REF(obj_j2);
                }
                VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
            });

        VRO_DELETE_LOCAL_REF(obj_j);
    });
}

VRO_METHOD(void, nativeStopRecording)(VRO_ARGS
                                      VRO_REF(VROARSceneController) sceneController_j) {
    VRO_METHOD_PREAMBLE;
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) {
            return;
        }
        std::shared_ptr<VROARSessionARCore> session =
            std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession());
        if (session) {
            session->stopRecording();
        }
    });
}

// Called by ARScene.dispose(): a scene replaced while the session lives on would leave
// its recording running (and the torch on). The session is taken now, while the scene
// still exists; the recording is stopped only if it still calls back into this ARScene.
// The session's global ref keeps a recording ARScene reachable, so a cleared weak ref
// means it is not this scene's recording.
VRO_METHOD(void, nativeStopRecordingIfOwner)(VRO_ARGS
                                             VRO_REF(VROARSceneController) sceneController_j) {
    VRO_METHOD_PREAMBLE;
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::shared_ptr<VROARSessionARCore> session = scene ?
        std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession()) : nullptr;
    if (!session) {
        return;
    }
    std::weak_ptr<VROARSessionARCore> session_w = session;
    VRO_WEAK obj_w = VRO_NEW_WEAK_GLOBAL_REF(obj);

    VROPlatformDispatchAsyncRenderer([session_w, obj_w] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT obj_j = VRO_NEW_LOCAL_REF(obj_w);
        std::shared_ptr<VROARSessionARCore> session = session_w.lock();
        if (session && !VRO_IS_OBJECT_NULL(obj_j) && session->isRecordingFor(obj_j)) {
            pinfo("ARScene disposed mid-recording: stopping its native recording");
            session->stopRecording();
        }
        if (!VRO_IS_OBJECT_NULL(obj_j)) {
            VRO_DELETE_LOCAL_REF(obj_j);
        }
        VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
    });
}

// Synchronous, direct read (no render-thread dispatch) — VROARRecordingStatus
// is a plain word-sized enum, so this is a status *poll*, not a mutation;
// matches how simple getters elsewhere in this file avoid the dispatch
// machinery that's only needed for callback-bearing operations.
VRO_METHOD(VRO_INT, nativeGetRecordingStatus)(VRO_ARGS
                                              VRO_REF(VROARSceneController) sceneController_j) {
    VRO_METHOD_PREAMBLE;
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return (VRO_INT) VROARRecordingStatus::Unsupported;
    }
    std::shared_ptr<VROARSessionARCore> session =
        std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession());
    if (!session) {
        return (VRO_INT) VROARRecordingStatus::Unsupported;
    }
    return (VRO_INT) session->getRecordingStatus();
}

// [valid, exposure s, ISO, light, light in lumens, tracking normal, turning deg/s,
// predicted blur px, dark]; see ARScene.CaptureConditions.
VRO_METHOD(VRO_DOUBLE_ARRAY, nativeGetCaptureConditions)(VRO_ARGS
                                                        VRO_REF(VROARSceneController) sceneController_j) {
    VRO_METHOD_PREAMBLE;
    VROARCaptureConditions c;
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::shared_ptr<VROARSession> session = scene ? scene->getARSession() : nullptr;
    if (session) {
        c = session->getCaptureConditions();
    }
    double values[9] = { c.valid ? 1.0 : 0.0, c.exposureSeconds, c.iso, c.lightIntensity,
                         c.lightInLumens ? 1.0 : 0.0, c.trackingNormal ? 1.0 : 0.0,
                         c.angularSpeedDegPerSec, c.predictedBlurPx, c.dark ? 1.0 : 0.0 };
    VRO_DOUBLE_ARRAY array = VRO_NEW_DOUBLE_ARRAY(9);
    VRO_DOUBLE_ARRAY_SET(array, 0, 9, values);
    return array;
}

VRO_METHOD(VRO_BOOL, nativeIsRecordingSupported)(VRO_ARGS
                                                  VRO_REF(VROARSceneController) sceneController_j,
                                                  VRO_BOOL depth) {
    VRO_METHOD_PREAMBLE;
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return false;
    }
    std::shared_ptr<VROARSession> session = scene->getARSession();
    if (!session || !session->isRecordingSupported()) {
        return false;
    }
    return !depth || session->isRecordingDepthSupported();
}

// Called by Java (ARSessionRecorder, via ARScene) when the encoder/sidecar
// hits an IOException mid-recording — flips native's getRecordingStatus() to
// IOError so the JS layer can surface it instead of silently losing frames.
VRO_METHOD(void, nativeReportRecordingError)(VRO_ARGS
                                             VRO_REF(VROARSceneController) sceneController_j,
                                             VRO_STRING error_j) {
    VRO_METHOD_PREAMBLE;
    std::string error = VRO_STRING_STL(error_j);
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, error] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) {
            return;
        }
        std::shared_ptr<VROARSessionARCore> session =
            std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession());
        if (session) {
            session->reportRecordingError(error);
        }
    });
}

// ARSessionRecorder's repack of one camera plane into the encoder's input, run on
// its recorder thread. Both buffers must be direct; false (nothing copied) when
// either is not, or the strides reach past either buffer, so Java falls back.
JNIEXPORT jboolean JNICALL
Java_com_viro_core_internal_ARSessionRecorder_nativeCopyPlane(JNIEnv *env, jclass clazz,
                                                              jobject src_j, jint srcOffset,
                                                              jint srcRowStride, jint srcPixelStride,
                                                              jobject dst_j, jint dstOffset,
                                                              jint dstRowStride, jint dstPixelStride,
                                                              jint w, jint h) {
    if (!src_j || !dst_j || w <= 0 || h <= 0 || srcOffset < 0 || dstOffset < 0 ||
        srcPixelStride <= 0 || dstPixelStride <= 0 ||
        srcRowStride < (w - 1) * srcPixelStride + 1 || dstRowStride < (w - 1) * dstPixelStride + 1) {
        return JNI_FALSE;
    }
    uint8_t *src = (uint8_t *) env->GetDirectBufferAddress(src_j);
    uint8_t *dst = (uint8_t *) env->GetDirectBufferAddress(dst_j);
    jlong srcCapacity = env->GetDirectBufferCapacity(src_j);
    jlong dstCapacity = env->GetDirectBufferCapacity(dst_j);
    jlong srcEnd = (jlong) srcOffset + (jlong) (h - 1) * srcRowStride + (jlong) (w - 1) * srcPixelStride + 1;
    jlong dstEnd = (jlong) dstOffset + (jlong) (h - 1) * dstRowStride + (jlong) (w - 1) * dstPixelStride + 1;
    if (!src || !dst || srcEnd > srcCapacity || dstEnd > dstCapacity) {
        return JNI_FALSE;
    }
    src += srcOffset;
    dst += dstOffset;
    if (srcPixelStride == 1 && dstPixelStride == 1) {
        for (int row = 0; row < h; row++) {
            memcpy(dst + (size_t) row * dstRowStride, src + (size_t) row * srcRowStride, (size_t) w);
        }
        return JNI_TRUE;
    }
    for (int row = 0; row < h; row++) {
        const uint8_t *s = src + (size_t) row * srcRowStride;
        uint8_t *d = dst + (size_t) row * dstRowStride;
        for (int col = 0; col < w; col++) {
            d[(size_t) col * dstPixelStride] = s[(size_t) col * srcPixelStride];
        }
    }
    return JNI_TRUE;
}

// WS-C: mirrors rvMatrixToCsvARC() (VROARSessionARCore.cpp) so a resolved
// anchor's transform can be threaded into loadWorldMeshFromFile().
static std::string rvMatrixToCsvJNI(const VROMatrix4f& m) {
    const float* a = m.getArray();
    std::string csv;
    char buf[32];
    for (int i = 0; i < 16; ++i) {
        snprintf(buf, sizeof(buf), i == 0 ? "%g" : ",%g", a[i]);
        csv += buf;
    }
    return csv;
}

VRO_METHOD(VRO_STRING, nativeGetCloudAnchorStatus)(VRO_ARGS
                                                   VRO_REF(VROARSceneController) sceneController_j) {
    VRO_METHOD_PREAMBLE;

    // "progress|message", empty when nothing is resolving. A delimited string
    // rather than a Java object because the error path next door already encodes
    // itself that way, and this is read by a poll rather than parsed deeply.
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene || !scene->getARSession()) return VRO_NEW_STRING("");

    std::string message;
    float progress = 0.0f;
    if (!scene->getARSession()->getCloudAnchorStatus(message, progress)) {
        return VRO_NEW_STRING("");
    }

    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f|", progress);
    std::string out = std::string(buf) + message;
    return VRO_NEW_STRING(out.c_str());
}

VRO_METHOD(void, nativeResolveCloudAnchor)(VRO_ARGS
                                           VRO_REF(VROARSceneController) sceneController_j,
                                           VRO_STRING cloudAnchorId_j) {
    VRO_METHOD_PREAMBLE;

    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    std::string cloudAnchorId = VRO_STRING_STL(cloudAnchorId_j);
    VRO_WEAK obj_w = VRO_NEW_WEAK_GLOBAL_REF(obj);

    VROPlatformDispatchAsyncRenderer([obj_w, cloudAnchorId, scene_w] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) {
            jniFireResolveFailure(obj_w, cloudAnchorId, "AR scene is gone");
            return;
        }
        scene->runWhenARSessionReady([obj_w, cloudAnchorId](std::shared_ptr<VROARSession> arSession) {
            std::shared_ptr<VROARSessionARCore> session = std::dynamic_pointer_cast<VROARSessionARCore>(arSession);
            if (!session) {
                jniFireResolveFailure(obj_w, cloudAnchorId, "Cloud anchors need an ARCore session");
                return;
            }
            session->resolveCloudAnchor(cloudAnchorId,
               [obj_w, cloudAnchorId](std::shared_ptr<VROARAnchor> cloudAnchor) {
                   // Success callback
                   VROPlatformDispatchAsyncApplication([obj_w, cloudAnchorId, cloudAnchor] {
                       VRO_ENV env = VROPlatformGetJNIEnv();

                       VRO_OBJECT obj_j = VRO_NEW_LOCAL_REF(obj_w);
                       if (VRO_IS_OBJECT_NULL(obj_j)) {
                           VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
                           return;
                       }

                       VRO_STRING cloudAnchorId_j = VRO_NEW_STRING(cloudAnchorId.c_str());
                       VRO_OBJECT anchor_j = ARUtilsCreateJavaARAnchorFromAnchor(cloudAnchor);

                       // Resolved cloud anchors don't have an ARNode - they're created by the cloud service
                       int nodeId = 0;
                       if (cloudAnchor->getARNode()) {
                           nodeId = cloudAnchor->getARNode()->getUniqueID();
                       }

                       // WS-C: lets the caller thread this straight into loadWorldMeshFromFile().
                       VRO_STRING resolvedTransform_j = VRO_NEW_STRING(rvMatrixToCsvJNI(cloudAnchor->getTransform()).c_str());

                       VROPlatformCallHostFunction(obj_j, "onResolveSuccess",
                                                   "(Ljava/lang/String;Lcom/viro/core/ARAnchor;ILjava/lang/String;)V",
                                                   cloudAnchorId_j, anchor_j, nodeId, resolvedTransform_j);

                       VRO_DELETE_LOCAL_REF(obj_j);
                       VRO_DELETE_WEAK_GLOBAL_REF(obj_w);
                   });
               },
               [obj_w, cloudAnchorId](std::string error) {
                   jniFireResolveFailure(obj_w, cloudAnchorId, error);
               });
        });
    });
}

VRO_METHOD(void, nativeSetReactVisionConfig)(VRO_ARGS
                                             VRO_REF(VROARSceneController) sceneController_j,
                                             VRO_STRING apiKey_j,
                                             VRO_STRING projectId_j,
                                             VRO_STRING endpoint_j) {
    VRO_METHOD_PREAMBLE;

    std::string apiKey    = VRO_STRING_STL(apiKey_j);
    std::string projectId = VRO_STRING_STL(projectId_j);
    std::string endpoint  = VRO_STRING_STL(endpoint_j);

    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, apiKey, projectId, endpoint] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) return;
        scene->runWhenARSessionReady([apiKey, projectId, endpoint](std::shared_ptr<VROARSession> arSession) {
            std::shared_ptr<VROARSessionARCore> session =
                std::dynamic_pointer_cast<VROARSessionARCore>(arSession);
            if (session) session->setReactVisionConfig(apiKey, projectId, endpoint);
        });
    });
}

VRO_METHOD(void, nativeSetGeospatialAnchorProvider)(VRO_ARGS
                                                    VRO_REF(VROARSceneController) sceneController_j,
                                                    VRO_STRING provider_j) {
    std::string providerStr = VRO_STRING_STL(provider_j);
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, providerStr] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) return;
        scene->runWhenARSessionReady([providerStr](std::shared_ptr<VROARSession> session) {
            VROGeospatialAnchorProvider p = (providerStr == "reactvision")
                ? VROGeospatialAnchorProvider::ReactVision
                : VROGeospatialAnchorProvider::None;
            session->setGeospatialAnchorProvider(p);
        });
    });
}


VRO_METHOD(void, nativeSetFrontCameraEnabled)(VRO_ARGS
                                              VRO_REF(VROARSceneController) sceneController_j,
                                              VRO_BOOL enabled) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, enabled] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) return;
        std::shared_ptr<VROARSession> session = scene->getARSession();
        if (!session) return;
        auto arcoreSession = std::dynamic_pointer_cast<VROARSessionARCore>(session);
        if (arcoreSession) {
            arcoreSession->setFrontCameraEnabled((bool)enabled);
        }
    });
}
VRO_METHOD(void, nativeSetOcclusionMode)(VRO_ARGS
                                          VRO_REF(VROARSceneController) sceneController_j,
                                          VRO_INT mode) {
    pinfo("[OCCLUSION JNI] nativeSetOcclusionMode called with mode: %d", mode);

    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, mode] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) {
            pinfo("[OCCLUSION JNI] Scene is null, cannot set occlusion mode");
            return;
        }
        pinfo("[OCCLUSION JNI] Scene valid, getting AR session");
        std::shared_ptr<VROARSession> session = scene->getARSession();
        if (session) {
            pinfo("[OCCLUSION JNI] Session valid, calling setOcclusionMode with mode %d", mode);
            VROOcclusionMode occlusionMode = static_cast<VROOcclusionMode>(mode);
            session->setOcclusionMode(occlusionMode);
        } else {
            pinfo("[OCCLUSION JNI] Session is null, cannot set occlusion mode");
        }
    });
}

VRO_METHOD(VRO_BOOL, nativeIsOcclusionSupported)(VRO_ARGS
                                                  VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return false;
    }
    std::shared_ptr<VROARSession> session = scene->getARSession();
    if (session) {
        return session->isOcclusionSupported();
    }
    return false;
}

VRO_METHOD(VRO_BOOL, nativeIsOcclusionModeSupported)(VRO_ARGS
                                                      VRO_REF(VROARSceneController) sceneController_j,
                                                      VRO_INT mode) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return false;
    }
    std::shared_ptr<VROARSession> session = scene->getARSession();
    if (session) {
        VROOcclusionMode occlusionMode = static_cast<VROOcclusionMode>(mode);
        return session->isOcclusionModeSupported(occlusionMode);
    }
    return false;
}

// +---------------------------------------------------------------------------+
// | World Mesh API
// +---------------------------------------------------------------------------+

VRO_METHOD(void, nativeSetWorldMeshEnabled)(VRO_ARGS
                                            VRO_REF(VROARSceneController) sceneController_j,
                                            VRO_BOOL enabled) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    VROPlatformDispatchAsyncRenderer([scene_w, enabled] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (scene) {
            scene->setWorldMeshEnabled(enabled);
        }
    });
}

VRO_METHOD(void, nativeSetDepthCaptureEnabled)(VRO_ARGS
                                               VRO_REF(VROARSceneController) sceneController_j,
                                               VRO_BOOL enabled) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    VROPlatformDispatchAsyncRenderer([scene_w, enabled] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        std::shared_ptr<VROARSession> session = scene ? scene->getARSession() : nullptr;
        if (session) {
            session->setDepthCaptureEnabled(enabled);
        }
    });
}

VRO_METHOD(void, nativeSetWorldMeshFusion)(VRO_ARGS
                                          VRO_REF(VROARSceneController) sceneController_j,
                                          VRO_BOOL accumulate,
                                          VRO_FLOAT voxelSize,
                                          VRO_INT maxMemoryMB) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    VROPlatformDispatchAsyncRenderer([scene_w, accumulate, voxelSize, maxMemoryMB] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) return;
        VROWorldMeshConfig config = scene->getWorldMeshConfig();
        config.accumulate = (bool) accumulate;
        if (voxelSize > 0.0f) config.voxelSize = voxelSize;
        if (maxMemoryMB > 0) config.maxMemoryMB = maxMemoryMB;
        scene->setWorldMeshConfig(config);
    });
}

VRO_METHOD(void, nativeSetWorldMeshDebugDrawColor)(VRO_ARGS
                                                  VRO_REF(VROARSceneController) sceneController_j,
                                                  VRO_FLOAT red,
                                                  VRO_FLOAT green,
                                                  VRO_FLOAT blue) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    VROPlatformDispatchAsyncRenderer([scene_w, red, green, blue] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) return;
        VROWorldMeshConfig config = scene->getWorldMeshConfig();
        config.debugDrawColor = { red, green, blue };
        scene->setWorldMeshConfig(config);
    });
}

VRO_METHOD(void, nativeResetWorldMesh)(VRO_ARGS
                                      VRO_REF(VROARSceneController) sceneController_j) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    VROPlatformDispatchAsyncRenderer([scene_w] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) return;
        std::shared_ptr<VROARWorldMesh> worldMesh = scene->getWorldMesh();
        if (worldMesh) worldMesh->resetAccumulation();
    });
}

VRO_METHOD(void, nativeSetWorldMeshConfig)(VRO_ARGS
                                           VRO_REF(VROARSceneController) sceneController_j,
                                           VRO_INT stride,
                                           VRO_FLOAT minConfidence,
                                           VRO_FLOAT maxDepth,
                                           VRO_DOUBLE updateIntervalMs,
                                           VRO_DOUBLE meshPersistenceMs,
                                           VRO_FLOAT friction,
                                           VRO_FLOAT restitution,
                                           VRO_STRING collisionTag_j,
                                           VRO_BOOL debugDrawEnabled) {
    std::string collisionTag = VRO_STRING_STL(collisionTag_j);
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, stride, minConfidence, maxDepth,
                                      updateIntervalMs, meshPersistenceMs,
                                      friction, restitution, collisionTag, debugDrawEnabled] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (scene) {
            // Not a default one: the fields missing here have setters of their own, and
            // resetting them for a moment would throw the fused room away.
            VROWorldMeshConfig config = scene->getWorldMeshConfig();
            config.stride = stride;
            config.minConfidence = minConfidence;
            config.maxDepth = maxDepth;
            config.updateIntervalMs = updateIntervalMs;
            config.meshPersistenceMs = meshPersistenceMs;
            config.friction = friction;
            config.restitution = restitution;
            config.collisionTag = collisionTag;
            config.debugDrawEnabled = debugDrawEnabled;
            scene->setWorldMeshConfig(config);
        }
    });
}

// WS-C: parses the CSV produced by rvMatrixToCsvARC() (this file) back into
// a VROMatrix4f. Returns identity if malformed (16 values expected).
static VROMatrix4f rvParseMatrixCsvARC(const std::string& csv) {
    float values[16];
    size_t start = 0;
    int i = 0;
    while (i < 16) {
        size_t comma = csv.find(',', start);
        std::string token = (comma == std::string::npos)
            ? csv.substr(start) : csv.substr(start, comma - start);
        values[i] = strtof(token.c_str(), nullptr);
        i++;
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    if (i != 16) {
        return VROMatrix4f();
    }
    return VROMatrix4f(values);
}

// WS-C: synchronous — returns the serialized current mesh, or null if there
// is no mesh yet. Java writes the bytes to a cache file (see
// ARScene.rvSnapshotWorldMeshToFile()). locationTransformCsv is the value
// finishScan() returned — there is no placed anchor to read a transform
// from otherwise.
VRO_METHOD(jbyteArray, nativeRvSnapshotWorldMesh)(VRO_ARGS
                                                  VRO_REF(VROARSceneController) sceneController_j,
                                                  jstring locationTransformCsv_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return nullptr;
    }

    std::shared_ptr<VROARWorldMesh> worldMesh = scene->getWorldMesh();
    if (!worldMesh) {
        return nullptr;
    }

    std::string csv = VRO_STRING_STL(locationTransformCsv_j);
    VROMatrix4f locationTransform = rvParseMatrixCsvARC(csv);

    std::vector<uint8_t> bytes = worldMesh->serializeCurrentMesh(locationTransform);
    if (bytes.empty()) {
        return nullptr;
    }

    jbyteArray result = env->NewByteArray((jsize)bytes.size());
    env->SetByteArrayRegion(result, 0, (jsize)bytes.size(),
                             reinterpret_cast<const jbyte*>(bytes.data()));
    return result;
}

// The mesh is taken here, on the caller's thread, so the scene can close while the rest runs.
VRO_METHOD(void, nativeRvSnapshotWorldMeshAsync)(VRO_ARGS
                                                 VRO_REF(VROARSceneController) sceneController_j,
                                                 jstring locationTransformCsv_j,
                                                 VRO_OBJECT callback) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::shared_ptr<VROARWorldMesh> worldMesh = scene ? scene->getWorldMesh() : nullptr;
    std::shared_ptr<VROARDepthMesh> mesh = worldMesh ? worldMesh->getCurrentMesh() : nullptr;
    const float voxelSize = worldMesh ? worldMesh->getConfig().voxelSize : 0;
    const VROMatrix4f locationTransform = rvParseMatrixCsvARC(VRO_STRING_STL(locationTransformCsv_j));
    VRO_OBJECT callback_g = VRO_NEW_GLOBAL_REF(callback);

    VROPlatformDispatchAsyncBackground([mesh, voxelSize, locationTransform, callback_g] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        const std::vector<uint8_t> bytes = VROARWorldMesh::serializeMesh(mesh, locationTransform, voxelSize);

        jbyteArray result = nullptr;
        if (!bytes.empty()) {
            result = env->NewByteArray((jsize)bytes.size());
            env->SetByteArrayRegion(result, 0, (jsize)bytes.size(),
                                    reinterpret_cast<const jbyte*>(bytes.data()));
        }
        VROPlatformCallHostFunction(callback_g, "onSnapshot", "([B)V", result);
        if (result) VRO_DELETE_LOCAL_REF(result);
        VRO_DELETE_GLOBAL_REF(callback_g);
    });
}

// WS-C: reverse of nativeRvSnapshotWorldMesh — load a resolved mesh snapshot
// and attach it for physics + visual occlusion. See VROARWorldMesh::
// attachResolvedMesh() for the (compile-verified only, not visually tested)
// occlusion geometry construction. Returns false if there's no scene, no
// world mesh (setWorldMeshEnabled(true) not called), or malformed bytes.
VRO_METHOD(jboolean, nativeRvLoadWorldMesh)(VRO_ARGS
                                            VRO_REF(VROARSceneController) sceneController_j,
                                            jbyteArray meshBytes_j,
                                            jstring resolvedTransformCsv_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return JNI_FALSE;
    }

    std::shared_ptr<VROARWorldMesh> worldMesh = scene->getWorldMesh();
    if (!worldMesh) {
        return JNI_FALSE;
    }

    jsize len = env->GetArrayLength(meshBytes_j);
    std::vector<uint8_t> bytes((size_t)len);
    env->GetByteArrayRegion(meshBytes_j, 0, len, reinterpret_cast<jbyte*>(bytes.data()));

    std::string csv = VRO_STRING_STL(resolvedTransformCsv_j);
    VROMatrix4f resolvedTransform = rvParseMatrixCsvARC(csv);

    std::shared_ptr<VROARDepthMesh> mesh = VROARWorldMesh::loadMeshSnapshot(bytes, resolvedTransform);
    if (!mesh) {
        return JNI_FALSE;
    }

    worldMesh->attachResolvedMesh(mesh, scene);
    return JNI_TRUE;
}

// The VPS location's mesh (an RVWM snapshot in the map's frame), placed each
// frame by the VPS fuser. See VROARScene::setVPSMapMesh(). Returns false for
// bytes that are not an RVWM snapshot, or without a scene.
VRO_METHOD(jboolean, nativeSetVPSMapMesh)(VRO_ARGS
                                          VRO_REF(VROARSceneController) sceneController_j,
                                          jbyteArray meshBytes_j,
                                          jboolean occlusion,
                                          jboolean physics) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return JNI_FALSE;
    }
    jsize len = env->GetArrayLength(meshBytes_j);
    std::vector<uint8_t> bytes((size_t)len);
    env->GetByteArrayRegion(meshBytes_j, 0, len, reinterpret_cast<jbyte*>(bytes.data()));
    return scene->setVPSMapMesh(bytes, occlusion == JNI_TRUE, physics == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

VRO_METHOD(void, nativeClearVPSMapMesh)(VRO_ARGS
                                        VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (scene) {
        scene->clearVPSMapMesh();
    }
}

VRO_METHOD(void, nativeAddVPSAnchorNode)(VRO_ARGS
                                         VRO_REF(VROARSceneController) sceneController_j,
                                         VRO_REF(VROVPSAnchorNode) node_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (scene) {
        scene->addVPSAnchorNode(VRO_REF_GET(VROVPSAnchorNode, node_j));
    }
}

VRO_METHOD(void, nativeRemoveVPSAnchorNode)(VRO_ARGS
                                            VRO_REF(VROARSceneController) sceneController_j,
                                            VRO_REF(VROVPSAnchorNode) node_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (scene) {
        scene->removeVPSAnchorNode(VRO_REF_GET(VROVPSAnchorNode, node_j));
    }
}

VRO_METHOD(void, nativeCaptureCameraFrame)(VRO_ARGS
                                           VRO_REF(VROARSceneController) sceneController_j,
                                           jstring key_j, jint maxSide) {
    std::string keyStr = VRO_STRING_STL(key_j);
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    auto fire = [weakObj, keyStr](std::shared_ptr<VROCameraFrame> frame) {
        VROPlatformDispatchAsyncApplication([weakObj, keyStr, frame] {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }
            jbyteArray jPixels = nullptr;
            jfloatArray jIntrinsics = nullptr, jPose = nullptr;
            if (frame) {
                jPixels = env->NewByteArray((jsize) frame->rgba.size());
                if (jPixels) {
                    env->SetByteArrayRegion(jPixels, 0, (jsize) frame->rgba.size(),
                                            reinterpret_cast<const jbyte *>(frame->rgba.data()));
                } else {
                    env->ExceptionClear(); // Out of memory: reported as no frame
                }
                const float intrinsics[4] = { frame->fx, frame->fy, frame->cx, frame->cy };
                jIntrinsics = env->NewFloatArray(4);
                env->SetFloatArrayRegion(jIntrinsics, 0, 4, intrinsics);
                // column-major, VROMatrix4f::getArray() order
                jPose = env->NewFloatArray(16);
                env->SetFloatArrayRegion(jPose, 0, 16, frame->worldFromCamera.getArray());
            }
            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VROPlatformCallHostFunction(localObj, "onCameraFrame", "(Ljava/lang/String;[BII[F[FD)V",
                                        jKey, jPixels, (jint) (frame ? frame->width : 0),
                                        (jint) (frame ? frame->height : 0), jIntrinsics, jPose,
                                        (jdouble) (frame ? frame->timestamp / 1e9 : 0)); // ARCore's are nanoseconds
            VRO_DELETE_LOCAL_REF(jKey);
            if (jPixels) VRO_DELETE_LOCAL_REF(jPixels);
            if (jIntrinsics) VRO_DELETE_LOCAL_REF(jIntrinsics);
            if (jPose) VRO_DELETE_LOCAL_REF(jPose);
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    };
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        fire(nullptr);
        return;
    }
    scene->captureCameraFrame((int) maxSide, fire);
}

VRO_METHOD(void, nativeCaptureVPSQueryFrame)(VRO_ARGS
                                             VRO_REF(VROARSceneController) sceneController_j,
                                             jstring key_j,
                                             jint maxSide) {
    std::string keyStr = VRO_STRING_STL(key_j);
    VRO_WEAK weakObj = VRO_NEW_WEAK_GLOBAL_REF(obj);
    auto fire = [weakObj, keyStr](bool ok, std::vector<uint8_t> gray, int w, int h,
                                  float fx, float fy, float cx, float cy, const VROMatrix4f &T_world_cam) {
        auto bytes = std::make_shared<std::vector<uint8_t>>(std::move(gray));
        // column-major, VROMatrix4f::getArray() order
        std::array<float, 16> pose;
        std::copy(T_world_cam.getArray(), T_world_cam.getArray() + 16, pose.begin());
        VROPlatformDispatchAsyncApplication([weakObj, keyStr, ok, bytes, w, h, fx, fy, cx, cy, pose] {
            VRO_ENV env = VROPlatformGetJNIEnv();
            VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(weakObj);
            if (VRO_IS_OBJECT_NULL(localObj)) {
                VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
                return;
            }
            jbyteArray jBytes = env->NewByteArray((jsize)bytes->size());
            if (!bytes->empty()) {
                env->SetByteArrayRegion(jBytes, 0, (jsize)bytes->size(),
                                        reinterpret_cast<const jbyte *>(bytes->data()));
            }
            jfloatArray jPose = env->NewFloatArray(16);
            env->SetFloatArrayRegion(jPose, 0, 16, pose.data());
            VRO_STRING jKey = VRO_NEW_STRING(keyStr.c_str());
            VROPlatformCallHostFunction(localObj, "onVPSQueryFrame", "(Ljava/lang/String;Z[BIIFFFF[F)V",
                                        jKey, (jboolean)ok, jBytes, (jint)w, (jint)h,
                                        (jfloat)fx, (jfloat)fy, (jfloat)cx, (jfloat)cy, jPose);
            VRO_DELETE_LOCAL_REF(jPose);
            VRO_DELETE_LOCAL_REF(jKey);
            VRO_DELETE_LOCAL_REF(jBytes);
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(weakObj);
        });
    };
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        fire(false, {}, 0, 0, 0, 0, 0, 0, VROMatrix4f());
        return;
    }
    scene->captureVPSQueryFrame((int)maxSide, fire);
}

// +---------------------------------------------------------------------------+
// | Scene Semantics API
// +---------------------------------------------------------------------------+

VRO_METHOD(jboolean, nativeIsSemanticModeSupported)(VRO_ARGS
                                                     VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return false;
    }
    std::shared_ptr<VROARSession> session = scene->getARSession();
    if (session) {
        return session->isSemanticModeSupported();
    }
    return false;
}

VRO_METHOD(void, nativeSetSemanticModeEnabled)(VRO_ARGS
                                                VRO_REF(VROARSceneController) sceneController_j,
                                                jboolean enabled) {
    std::weak_ptr<VROARScene> scene_w = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());

    VROPlatformDispatchAsyncRenderer([scene_w, enabled] {
        std::shared_ptr<VROARScene> scene = scene_w.lock();
        if (!scene) {
            return;
        }
        std::shared_ptr<VROARSession> session = scene->getARSession();
        if (session) {
            session->setSemanticModeEnabled(enabled);
        }
    });
}

VRO_METHOD(jfloat, nativeGetSemanticLabelFraction)(VRO_ARGS
                                                    VRO_REF(VROARSceneController) sceneController_j,
                                                    jint labelIndex) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return 0.0f;
    }
    std::shared_ptr<VROARSession> session = scene->getARSession();
    if (session) {
        std::unique_ptr<VROARFrame> &frame = session->getLastFrame();
        if (frame) {
            VROSemanticLabel label = static_cast<VROSemanticLabel>(labelIndex);
            return frame->getSemanticLabelFraction(label);
        }
    }
    return 0.0f;
}

// Whether this scene runs on a headset's OpenXR session (Quest), where recording
// takes its frames from the passthrough camera instead of the AR session.
VRO_METHOD(VRO_BOOL, nativeIsOpenXRSession)(VRO_ARGS
                                            VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    return scene && std::dynamic_pointer_cast<VROARSessionOpenXR>(scene->getARSession()) != nullptr;
}

// The head pose at a CLOCK_MONOTONIC time: [qx, qy, qz, qw, px, py, pz] in the
// scene's world, or null when the headset cannot say.
VRO_METHOD(jfloatArray, nativeLocateHeadAt)(VRO_ARGS
                                            VRO_REF(VROARSceneController) sceneController_j,
                                            jlong monotonicNs) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::shared_ptr<VROARSessionOpenXR> session = scene ?
        std::dynamic_pointer_cast<VROARSessionOpenXR>(scene->getARSession()) : nullptr;
    float pose[7];
    if (!session || !session->locateHeadAtMonotonicNs((int64_t) monotonicNs, pose)) {
        return nullptr;
    }
    jfloatArray result = env->NewFloatArray(7);
    if (result) {
        env->SetFloatArrayRegion(result, 0, 7, pose);
    }
    return result;
}

// A passthrough camera frame for the headset's image targets (luma plane, the camera's
// pose [qx, qy, qz, qw, px, py, pz] and its intrinsics). Runs the search on the calling
// (camera) thread; anchors move on the renderer thread. Returns how many were found.
VRO_METHOD(jint, nativeProcessCameraFrame)(VRO_ARGS
                                           VRO_REF(VROARSceneController) sceneController_j,
                                           jbyteArray y_j, jint width, jint height, jint stride,
                                           jfloatArray pose_j, jfloat fx, jfloat fy, jfloat cx, jfloat cy) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::shared_ptr<VROARSessionOpenXR> session = scene ?
        std::dynamic_pointer_cast<VROARSessionOpenXR>(scene->getARSession()) : nullptr;
    if (!session || !y_j || !pose_j || env->GetArrayLength(pose_j) < 7) {
        return 0;
    }
    if ((jlong) env->GetArrayLength(y_j) < (jlong) stride * (height - 1) + width) {
        return 0;
    }
    float pose[7];
    env->GetFloatArrayRegion(pose_j, 0, 7, pose);
    jbyte *y = env->GetByteArrayElements(y_j, nullptr);
    int found = session->processCameraFrame((const uint8_t *) y, width, height, stride, pose, fx, fy, cx, cy);
    env->ReleaseByteArrayElements(y_j, y, JNI_ABORT);
    return found;
}

VRO_METHOD(VRO_BOOL, nativeHasImageTargets)(VRO_ARGS
                                            VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    std::shared_ptr<VROARSessionOpenXR> session = scene ?
        std::dynamic_pointer_cast<VROARSessionOpenXR>(scene->getARSession()) : nullptr;
    return session && session->hasImageTargets();
}

/*
 The frame's whole depth map, packed as one float array so the copy crosses JNI once:
 [width, height, confidenceWidth, confidenceHeight, fx, fy, cx, cy, cameraToWorld[16],
  depth[width * height], confidence[confidenceWidth * confidenceHeight]].
 Null when the frame has no depth.
 */
VRO_METHOD(jfloatArray, nativeGetDepthMap)(VRO_ARGS
                                           VRO_REF(VROARSceneController) sceneController_j) {
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(
            VRO_REF_GET(VROARSceneController, sceneController_j)->getScene());
    if (!scene) {
        return nullptr;
    }
    std::shared_ptr<VROARSession> session = scene->getARSession();
    if (!session) {
        return nullptr;
    }
    std::unique_ptr<VROARFrame> &frame = session->getLastFrame();
    VROARDepthMap map;
    if (!frame || !frame->getDepthMap(&map) || map.depth.empty()) {
        return nullptr;
    }

    const int header = 8 + 16;
    std::vector<float> packed;
    packed.reserve(header + map.depth.size() + map.confidence.size());
    packed.push_back((float) map.width);
    packed.push_back((float) map.height);
    packed.push_back((float) map.confidenceWidth);
    packed.push_back((float) map.confidenceHeight);
    packed.push_back(map.fx);
    packed.push_back(map.fy);
    packed.push_back(map.cx);
    packed.push_back(map.cy);
    for (int i = 0; i < 16; i++) {
        packed.push_back(map.cameraToWorld[i]);
    }
    packed.insert(packed.end(), map.depth.begin(), map.depth.end());
    packed.insert(packed.end(), map.confidence.begin(), map.confidence.end());

    jfloatArray result = env->NewFloatArray((jsize) packed.size());
    if (result) {
        env->SetFloatArrayRegion(result, 0, (jsize) packed.size(), packed.data());
    }
    return result;
}

}  // extern "C"

// +---------------------------------------------------------------------------+
// | Declarative Delegate
// +---------------------------------------------------------------------------+

void ARDeclarativeSceneDelegate::onTrackingUpdated(VROARTrackingState state,
                                                   VROARTrackingStateReason reason) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, state, reason] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VROPlatformCallHostFunction(localObj, "onTrackingUpdated", "(II)V", state, reason);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARDeclarativeSceneDelegate::onAmbientLightUpdate(float intensity, VROVector3f color) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, intensity, color] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VROPlatformCallHostFunction(localObj, "onAmbientLightUpdate", "(FFFF)V",
                                    intensity, color.x, color.y, color.z);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARDeclarativeSceneDelegate::onDepthReady() {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VROPlatformCallHostFunction(localObj, "onDepthReady", "()V");
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARDeclarativeSceneDelegate::anchorWasDetected(std::shared_ptr<VROARAnchor> anchor) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, anchor] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VRO_OBJECT janchor = ARUtilsCreateJavaARAnchorFromAnchor(anchor);
        if (VRO_IS_OBJECT_NULL(janchor)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }
        VRO_REF(VROARNode) nodeNativeRef = 0;
        VROPlatformCallHostFunction(localObj, "onAnchorFound",
                                    "(Lcom/viro/core/ARAnchor;J)V",
                                    janchor, nodeNativeRef);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARDeclarativeSceneDelegate::anchorWillUpdate(std::shared_ptr<VROARAnchor> anchor) {

}

void ARDeclarativeSceneDelegate::anchorDidUpdate(std::shared_ptr<VROARAnchor> anchor) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, anchor] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VRO_OBJECT janchor = ARUtilsCreateJavaARAnchorFromAnchor(anchor);
        if (VRO_IS_OBJECT_NULL(janchor)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }
        VROPlatformCallHostFunction(localObj, "onAnchorUpdated",
                                    "(Lcom/viro/core/ARAnchor;I)V",
                                    janchor, 0);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARDeclarativeSceneDelegate::anchorWasRemoved(std::shared_ptr<VROARAnchor> anchor) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, anchor] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VRO_OBJECT janchor = ARUtilsCreateJavaARAnchorFromAnchor(anchor);
        if (VRO_IS_OBJECT_NULL(janchor)) {
            VRO_DELETE_LOCAL_REF(localObj);
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }
        VROPlatformCallHostFunction(localObj, "onAnchorRemoved",
                                    "(Lcom/viro/core/ARAnchor;I)V",
                                    janchor, 0);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

// +---------------------------------------------------------------------------+
// | Imperative Delegate
// +---------------------------------------------------------------------------+

void ARImperativeSceneDelegate::onTrackingUpdated(VROARTrackingState state,
                                                  VROARTrackingStateReason reason) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, state, reason] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VROPlatformCallHostFunction(localObj, "onTrackingUpdated", "(II)V", state, reason);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARImperativeSceneDelegate::onAmbientLightUpdate(float intensity,
                                                     VROVector3f color) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak, intensity, color] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VROPlatformCallHostFunction(localObj, "onAmbientLightUpdate", "(FFFF)V",
                                    intensity, color.x, color.y, color.z);
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARImperativeSceneDelegate::onDepthReady() {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK jObjWeak = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    VROPlatformDispatchAsyncApplication([jObjWeak] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT localObj = VRO_NEW_LOCAL_REF(jObjWeak);
        if (VRO_IS_OBJECT_NULL(localObj)) {
            VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
            return;
        }

        VROPlatformCallHostFunction(localObj, "onDepthReady", "()V");
        VRO_DELETE_LOCAL_REF(localObj);
        VRO_DELETE_WEAK_GLOBAL_REF(jObjWeak);
    });
}

void ARImperativeSceneDelegate::anchorWasDetected(std::shared_ptr<VROARAnchor> anchor, std::shared_ptr<VROARNode> node) {
    VRO_ENV env = VROPlatformGetJNIEnv();

    VRO_WEAK object_w = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    std::weak_ptr<VROARAnchor> anchor_w = anchor;

    VROPlatformDispatchAsyncApplication([object_w, anchor_w, node] {
        VRO_ENV env = VROPlatformGetJNIEnv();

        VRO_OBJECT object = VRO_NEW_LOCAL_REF(object_w);
        if (VRO_IS_OBJECT_NULL(object)) {
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }
        std::shared_ptr<VROARAnchor> anchor_s = anchor_w.lock();
        if (!anchor_s) {
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }

        VRO_OBJECT anchor_j = ARUtilsCreateJavaARAnchorFromAnchor(anchor_s);
        if (VRO_IS_OBJECT_NULL(anchor_j)) {
            VRO_DELETE_LOCAL_REF(object);
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }
        VRO_REF(VROARNode) node_j = VRO_REF_NEW(VROARNode, node);
        VROPlatformCallHostFunction(object, "onAnchorFound",
                                    "(Lcom/viro/core/ARAnchor;J)V",
                                    anchor_j, node_j);
        VRO_DELETE_LOCAL_REF(object);
        VRO_DELETE_WEAK_GLOBAL_REF(object_w);
    });
}

void ARImperativeSceneDelegate::anchorWillUpdate(std::shared_ptr<VROARAnchor> anchor, std::shared_ptr<VROARNode> node) {

}

void ARImperativeSceneDelegate::anchorDidUpdate(std::shared_ptr<VROARAnchor> anchor, std::shared_ptr<VROARNode> node) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    passert (node != nullptr);

    VRO_WEAK object_w = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);
    std::weak_ptr<VROARAnchor> anchor_w = anchor;

    VROPlatformDispatchAsyncApplication([object_w, anchor_w, node] {
        VRO_ENV env = VROPlatformGetJNIEnv();

        VRO_OBJECT object = VRO_NEW_LOCAL_REF(object_w);
        if (VRO_IS_OBJECT_NULL(object)) {
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }
        std::shared_ptr<VROARAnchor> anchor_s = anchor_w.lock();
        if (!anchor_s) {
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }

        VRO_OBJECT anchor_j = ARUtilsCreateJavaARAnchorFromAnchor(anchor_s);
        if (VRO_IS_OBJECT_NULL(anchor_j)) {
            VRO_DELETE_LOCAL_REF(object);
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }
        VROPlatformCallHostFunction(object, "onAnchorUpdated",
                                    "(Lcom/viro/core/ARAnchor;I)V",
                                    anchor_j, node->getUniqueID());
        VRO_DELETE_LOCAL_REF(object);
        VRO_DELETE_WEAK_GLOBAL_REF(object_w);
    });
}

void ARImperativeSceneDelegate::anchorWasRemoved(std::shared_ptr<VROARAnchor> anchor, std::shared_ptr<VROARNode> node) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_WEAK object_w = VRO_NEW_WEAK_GLOBAL_REF(_javaObject);

    VROPlatformDispatchAsyncApplication([object_w, anchor, node] {
        VRO_ENV env = VROPlatformGetJNIEnv();

        VRO_OBJECT object = VRO_NEW_LOCAL_REF(object_w);
        if (VRO_IS_OBJECT_NULL(object)) {
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }

        VRO_OBJECT anchor_j = ARUtilsCreateJavaARAnchorFromAnchor(anchor);
        if (VRO_IS_OBJECT_NULL(anchor_j)) {
            VRO_DELETE_LOCAL_REF(object);
            VRO_DELETE_WEAK_GLOBAL_REF(object_w);
            return;
        }
        VROPlatformCallHostFunction(object, "onAnchorRemoved",
                                    "(Lcom/viro/core/ARAnchor;I)V",
                                    anchor_j, node->getUniqueID());
        VRO_DELETE_LOCAL_REF(object);
        VRO_DELETE_WEAK_GLOBAL_REF(object_w);
    });
}