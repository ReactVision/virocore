//
//  ARCore_Native_JNI.cpp
//  Viro
//
//  Created by Raj Advani on 9/27/17.
//  Copyright © 2017 Viro Media. All rights reserved.
//

#include "ARCore_Native.h"
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <camera/NdkCameraMetadataTags.h>
#include <android/log.h>

#ifndef LOG_TAG
#define LOG_TAG "Viro"
#endif
#define pinfo(...) \
    do { \
        __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__); \
    } while (0)

namespace arcore {

    struct TerrainAnchorCallbackData {
        std::function<void(Anchor *anchor)> onSuccess;
        std::function<void(std::string error)> onFailure;
        ArSession *session;
    };

    void terrainAnchorCallback(void *context, ArAnchor *anchor, ArTerrainAnchorState state) {
        TerrainAnchorCallbackData *data = (TerrainAnchorCallbackData *)context;
        if (state == AR_TERRAIN_ANCHOR_STATE_SUCCESS) {
            Anchor *nativeAnchor = new AnchorNative(anchor, data->session);
            data->onSuccess(nativeAnchor);
        } else {
            data->onFailure("Failed to resolve terrain anchor: " + std::to_string(state));
            if (anchor) ArAnchor_release(anchor);
        }
        delete data;
    }

    struct RooftopAnchorCallbackData {
        std::function<void(Anchor *anchor)> onSuccess;
        std::function<void(std::string error)> onFailure;
        ArSession *session;
    };

    void rooftopAnchorCallback(void *context, ArAnchor *anchor, ArRooftopAnchorState state) {
        RooftopAnchorCallbackData *data = (RooftopAnchorCallbackData *)context;
        if (state == AR_ROOFTOP_ANCHOR_STATE_SUCCESS) {
            Anchor *nativeAnchor = new AnchorNative(anchor, data->session);
            data->onSuccess(nativeAnchor);
        } else {
            data->onFailure("Failed to resolve rooftop anchor: " + std::to_string(state));
            if (anchor) ArAnchor_release(anchor);
        }
        delete data;
    }

    struct VpsAvailabilityCallbackData {
        std::function<void(VPSAvailability)> callback;
    };

    void vpsAvailabilityCallback(void *context, ArVpsAvailability availability) {
        VpsAvailabilityCallbackData *data = (VpsAvailabilityCallbackData *)context;
        VPSAvailability result;
        switch (availability) {
            case AR_VPS_AVAILABILITY_AVAILABLE:
                result = VPSAvailability::Available;
                break;
            case AR_VPS_AVAILABILITY_UNAVAILABLE:
                result = VPSAvailability::Unavailable;
                break;
            case AR_VPS_AVAILABILITY_ERROR_NETWORK_CONNECTION:
                result = VPSAvailability::ErrorNetwork;
                break;
            case AR_VPS_AVAILABILITY_ERROR_RESOURCE_EXHAUSTED:
                result = VPSAvailability::ErrorResourceExhausted;
                break;
            case AR_VPS_AVAILABILITY_ERROR_INTERNAL:
                result = VPSAvailability::ErrorInternal;
                break;
            case AR_VPS_AVAILABILITY_UNKNOWN:
            default:
                result = VPSAvailability::Unknown;
                break;
        }
        if (data->callback) {
            data->callback(result);
        }
        delete data;
    }

#pragma mark - Conversion

    AnchorAcquireStatus convertAnchorStatus(ArStatus status) {
        switch (status) {
            case AR_SUCCESS:
                return AnchorAcquireStatus::Success;
            case AR_ERROR_NOT_TRACKING:
                return AnchorAcquireStatus::ErrorNotTracking;
            case AR_ERROR_SESSION_PAUSED:
                return AnchorAcquireStatus::ErrorSessionPaused;
            case AR_ERROR_RESOURCE_EXHAUSTED:
                return AnchorAcquireStatus::ErrorResourceExhausted;
            case AR_ERROR_DEADLINE_EXCEEDED:
                return AnchorAcquireStatus::ErrorDeadlineExceeded;
            case AR_ERROR_CLOUD_ANCHORS_NOT_CONFIGURED:
                return AnchorAcquireStatus::ErrorCloudAnchorsNotConfigured;
            case AR_ERROR_ANCHOR_NOT_SUPPORTED_FOR_HOSTING:
                return AnchorAcquireStatus::ErrorAnchorNotSupportedForHosting;
            default:
                return AnchorAcquireStatus::ErrorUnknown;
        }
    }

#pragma mark - Config

    ConfigNative::~ConfigNative() {
        ArConfig_destroy(_config);
    }

    void ConfigNative::setAugmentedImageDatabase(AugmentedImageDatabase *database) {
        ArConfig_setAugmentedImageDatabase(((AugmentedImageDatabaseNative *) database)->_session,
                                           _config,
                                           ((AugmentedImageDatabaseNative *) database)->_database);
    }

    void ConfigNative::setAugmentedFaceMode(bool enabled) {
        ArAugmentedFaceMode mode = enabled
            ? AR_AUGMENTED_FACE_MODE_MESH3D
            : AR_AUGMENTED_FACE_MODE_DISABLED;
        __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                            "Setting ARCore augmented face mode: %s",
                            enabled ? "MESH3D (front camera)" : "DISABLED");
        ArConfig_setAugmentedFaceMode(_session, _config, mode);
    }

    void ConfigNative::setTorchEnabled(bool enabled) {
        ArConfig_setFlashMode(_session, _config, enabled ? AR_FLASH_MODE_TORCH : AR_FLASH_MODE_OFF);
    }

#pragma mark - AugmentedImageDatabase

    AugmentedImageDatabaseNative::~AugmentedImageDatabaseNative() {
        if (_database) {
            ArAugmentedImageDatabase_destroy(_database);
        }
    }

    AugmentedImageDatabaseStatus
    AugmentedImageDatabaseNative::addImageWithPhysicalSize(const char *image_name,
                                                           const uint8_t *image_grayscale_pixels,
                                                           int32_t image_width_in_pixels,
                                                           int32_t image_height_in_pixels,
                                                           int32_t image_stride_in_pixels,
                                                           float image_width_in_meters,
                                                           int32_t *out_index) {
        ArStatus status = ArAugmentedImageDatabase_addImageWithPhysicalSize(_session, _database,
                                                                            image_name,
                                                                            image_grayscale_pixels,
                                                                            image_width_in_pixels,
                                                                            image_height_in_pixels,
                                                                            image_stride_in_pixels,
                                                                            image_width_in_meters,
                                                                            out_index);

        if (status == AR_ERROR_IMAGE_INSUFFICIENT_QUALITY) {
            return AugmentedImageDatabaseStatus::ImageInsufficientQuality;
        } else {
            return AugmentedImageDatabaseStatus::Success;
        }
    }

#pragma mark - Pose

    PoseNative::~PoseNative() {
        ArPose_destroy(_pose);
    }

    void PoseNative::toMatrix(float *outMatrix) {
        ArPose_getMatrix(_session, _pose, outMatrix);
    }

#pragma mark - AnchorList

    AnchorListNative::~AnchorListNative() {
        ArAnchorList_destroy(_anchorList);
    }

    Anchor *AnchorListNative::acquireItem(int index) {
        ArAnchor *anchor;
        ArAnchorList_acquireItem(_session, _anchorList, index, &anchor);
        return new AnchorNative(anchor, _session);
    }

    int AnchorListNative::size() {
        int size;
        ArAnchorList_getSize(_session, _anchorList, &size);
        return size;
    }

#pragma mark - Anchor

    AnchorNative::AnchorNative(ArAnchor *anchor, ArSession *session) : _anchor(anchor), _session(session) {
    }

    AnchorNative::~AnchorNative() {
        ArAnchor_release(_anchor);
    }

    uint64_t AnchorNative::getHashCode() {
        return reinterpret_cast<uint64_t>(_anchor);
    }

    uint64_t AnchorNative::getId() {
        return reinterpret_cast<uint64_t>(_anchor);
    }

    void AnchorNative::getPose(Pose *outPose) {
        ArAnchor_getPose(_session, _anchor, ((PoseNative *) outPose)->_pose);
    }

    void AnchorNative::getTransform(float *outTransform) {
        ArPose *pose;
        ArPose_create(_session, nullptr, &pose);
        ArAnchor_getPose(_session, _anchor, pose);
        ArPose_getMatrix(_session, pose, outTransform);
        ArPose_destroy(pose);
    }

    TrackingState AnchorNative::getTrackingState() {
        ArTrackingState trackingState;
        ArAnchor_getTrackingState(_session, _anchor, &trackingState);

        if (trackingState == AR_TRACKING_STATE_TRACKING) {
            return TrackingState::Tracking;
        } else {
            return TrackingState::NotTracking;
        }
    }

    void AnchorNative::acquireCloudAnchorId(char **outCloudAnchorId) {
        ArAnchor_acquireCloudAnchorId(_session, _anchor, outCloudAnchorId);
    }

    CloudAnchorState AnchorNative::getCloudAnchorState() {
        ArCloudAnchorState state;
        ArAnchor_getCloudAnchorState(_session, _anchor, &state);
        switch (state) {
            case AR_CLOUD_ANCHOR_STATE_NONE:
                return CloudAnchorState::None;
            case AR_CLOUD_ANCHOR_STATE_TASK_IN_PROGRESS:
                return CloudAnchorState::TaskInProgress;
            case AR_CLOUD_ANCHOR_STATE_SUCCESS:
                return CloudAnchorState::Success;
            case AR_CLOUD_ANCHOR_STATE_ERROR_INTERNAL:
                return CloudAnchorState::ErrorInternal;
            case AR_CLOUD_ANCHOR_STATE_ERROR_NOT_AUTHORIZED:
                return CloudAnchorState::ErrorNotAuthorized;
            case AR_CLOUD_ANCHOR_STATE_ERROR_SERVICE_UNAVAILABLE:
                return CloudAnchorState::ErrorServiceUnavailable;
            case AR_CLOUD_ANCHOR_STATE_ERROR_RESOURCE_EXHAUSTED:
                return CloudAnchorState::ErrorResourceExhausted;
            case AR_CLOUD_ANCHOR_STATE_ERROR_HOSTING_DATASET_PROCESSING_FAILED:
                return CloudAnchorState::ErrorDatasetProcessingFailed;
            case AR_CLOUD_ANCHOR_STATE_ERROR_CLOUD_ID_NOT_FOUND:
                return CloudAnchorState::ErrorCloudIDNotFound;
            case AR_CLOUD_ANCHOR_STATE_ERROR_RESOLVING_LOCALIZATION_NO_MATCH:
                return CloudAnchorState::ErrorResolvingLocalizationNoMatch;
            case AR_CLOUD_ANCHOR_STATE_ERROR_RESOLVING_SDK_VERSION_TOO_OLD:
                return CloudAnchorState::ErrorResolvingSDKVersionTooOld;
            case AR_CLOUD_ANCHOR_STATE_ERROR_RESOLVING_SDK_VERSION_TOO_NEW:
                return CloudAnchorState::ErrorResolvingSDKVersionTooNew;
            default:
                return CloudAnchorState::ErrorInternal;
        }
    }

    void AnchorNative::detach() {
        ArAnchor_detach(_session, _anchor);
    }

#pragma mark - TrackableList

    TrackableListNative::~TrackableListNative() {
        ArTrackableList_destroy(_trackableList);
    }

    Trackable *TrackableListNative::acquireItem(int index) {
        ArTrackable *trackable;
        ArTrackableList_acquireItem(_session, _trackableList, index, &trackable);

        ArTrackableType type;
        ArTrackable_getType(_session, trackable, &type);
        if (type == AR_TRACKABLE_PLANE) {
            return new PlaneNative(ArAsPlane(trackable), _session);
        } else if (type == AR_TRACKABLE_AUGMENTED_IMAGE) {
            return new AugmentedImageNative(ArAsAugmentedImage(trackable), _session);
        } else {
            return nullptr;
        }
    }

    int TrackableListNative::size() {
        int size;
        ArTrackableList_getSize(_session, _trackableList, &size);
        return size;
    }

#pragma mark - Plane

    PlaneNative::PlaneNative(ArPlane *plane, ArSession *session) :
            _trackable(ArAsTrackable(plane)), _plane(plane), _session(session) {

    }

    PlaneNative::~PlaneNative() {
        ArTrackable_release(_trackable);
    }

    Anchor *PlaneNative::acquireAnchor(Pose *pose) {
        ArAnchor *anchor;
        ArStatus status = ArTrackable_acquireNewAnchor(_session, _trackable, ((PoseNative *) pose)->_pose, &anchor);
        if (status == AR_SUCCESS) {
            return new AnchorNative(anchor, _session);
        } else {
            return nullptr;
        };
    }

    TrackingState PlaneNative::getTrackingState() {
        ArTrackingState trackingState;
        ArTrackable_getTrackingState(_session, _trackable, &trackingState);

        if (trackingState == AR_TRACKING_STATE_TRACKING) {
            return TrackingState::Tracking;
        } else {
            return TrackingState::NotTracking;
        }
    }

    TrackableType PlaneNative::getType() {
        ArTrackableType type;
        ArTrackable_getType(_session, _trackable, &type);

        if (type == AR_TRACKABLE_PLANE) {
            return TrackableType::Plane;
        } else if (type == AR_TRACKABLE_DEPTH_POINT) {
            return TrackableType::DepthPoint;
        } else if (type == AR_TRACKABLE_INSTANT_PLACEMENT_POINT) {
            return TrackableType::InstantPlacementPoint;
        } else {
            return TrackableType::Point;
        }
    }

    uint64_t PlaneNative::getHashCode() {
        return reinterpret_cast<uint64_t>(_plane);
    }

    void PlaneNative::getCenterPose(Pose *outPose) {
        ArPlane_getCenterPose(_session, _plane, ((PoseNative *) outPose)->_pose);
    }

    float PlaneNative::getExtentX() {
        float extent;
        ArPlane_getExtentX(_session, _plane, &extent);
        return extent;
    }

    float PlaneNative::getExtentZ() {
        float extent;
        ArPlane_getExtentZ(_session, _plane, &extent);
        return extent;
    }

    Plane *PlaneNative::acquireSubsumedBy() {
        ArPlane *subsumedBy;
        ArPlane_acquireSubsumedBy(_session, _plane, &subsumedBy);
        return subsumedBy != NULL ? new PlaneNative(subsumedBy, _session) : NULL;
    }

    PlaneType PlaneNative::getPlaneType() {
        ArPlaneType type;
        ArPlane_getType(_session, _plane, &type);

        if (type == AR_PLANE_HORIZONTAL_DOWNWARD_FACING) {
            return PlaneType::HorizontalDownward;
        } else if (type == AR_PLANE_HORIZONTAL_UPWARD_FACING) {
            return PlaneType::HorizontalUpward;
        } else if (type == AR_PLANE_VERTICAL) {
            return PlaneType::Vertical;
        } else {
            return PlaneType::HorizontalUpward;
        }
    }

    bool PlaneNative::isPoseInExtents(const Pose *pose) {
        int result;
        ArPlane_isPoseInExtents(_session, _plane, ((PoseNative *) pose)->_pose, &result);
        return (bool) result;
    }

    float *PlaneNative::getPolygon() {
        int32_t polygon_length;
        ArPlane_getPolygonSize(_session, _plane, &polygon_length);

        float *polygonBoundaryVertices = new float[polygon_length];
        if (polygon_length == 0) {
            return polygonBoundaryVertices;
        }

        ArPlane_getPolygon(_session, _plane, polygonBoundaryVertices);
        return polygonBoundaryVertices;
    }

    int PlaneNative::getPolygonSize() {
        int32_t polygon_length;
        ArPlane_getPolygonSize(_session, _plane, &polygon_length);
        return polygon_length;
    }

    bool PlaneNative::isPoseInPolygon(const Pose *pose) {
        int result;
        ArPlane_isPoseInPolygon(_session, _plane, ((PoseNative *) pose)->_pose, &result);
        return (bool) result;
    }

#pragma mark - AugmentedImage

    AugmentedImageNative::AugmentedImageNative(ArAugmentedImage *image, ArSession *session) :
            _trackable(ArAsTrackable(image)), _image(image), _session(session) {
    }

    AugmentedImageNative::~AugmentedImageNative() {
        ArTrackable_release(_trackable);
    }

    Anchor *AugmentedImageNative::acquireAnchor(Pose *pose) {
        ArAnchor *anchor;
        ArTrackable_acquireNewAnchor(_session, _trackable, ((PoseNative *) pose)->_pose, &anchor);
        return new AnchorNative(anchor, _session);
    }

    TrackingMethod AugmentedImageNative::getTrackingMethod() {
        ArAugmentedImageTrackingMethod trackingMethod;
        ArAugmentedImage_getTrackingMethod(_session, ArAsAugmentedImage(_trackable), &trackingMethod);

        if (trackingMethod == AR_AUGMENTED_IMAGE_TRACKING_METHOD_FULL_TRACKING) {
            return TrackingMethod::Tracking;
        } else if (trackingMethod == AR_AUGMENTED_IMAGE_TRACKING_METHOD_LAST_KNOWN_POSE) {
            return TrackingMethod::LastKnownPose;
        } else {
            return TrackingMethod::NotTracking;
        }
    }

    TrackingState AugmentedImageNative::getTrackingState() {
        ArTrackingState trackingState;
        ArTrackable_getTrackingState(_session, _trackable, &trackingState);

        if (trackingState == AR_TRACKING_STATE_TRACKING) {
            return TrackingState::Tracking;
        } else {
            return TrackingState::NotTracking;
        }
    }

    TrackableType AugmentedImageNative::getType() {
        ArTrackableType type;
        ArTrackable_getType(_session, _trackable, &type);

        if (type == AR_TRACKABLE_AUGMENTED_IMAGE) {
            return TrackableType::Image;
        } else {
            return TrackableType::Point;
        }
    }

    char *AugmentedImageNative::getName() {
        char *name;
        ArAugmentedImage_acquireName(_session, _image, &name);
        return name;
    }

    void AugmentedImageNative::getCenterPose(Pose *outPose) {
        ArAugmentedImage_getCenterPose(_session, _image, ((PoseNative *) outPose)->_pose);
    }

    float AugmentedImageNative::getExtentX() {
        float extent;
        ArAugmentedImage_getExtentX(_session, _image, &extent);
        return extent;
    }

    float AugmentedImageNative::getExtentZ() {
        float extent;
        ArAugmentedImage_getExtentZ(_session, _image, &extent);
        return extent;
    }

    int32_t AugmentedImageNative::getIndex() {
        int32_t index;
        ArAugmentedImage_getIndex(_session, _image, &index);
        return index;
    }

#pragma mark - LightEstimate

    LightEstimateNative::~LightEstimateNative() {
        ArLightEstimate_destroy(_lightEstimate);
    }

    float LightEstimateNative::getPixelIntensity() {
        float intensity;
        ArLightEstimate_getPixelIntensity(_session, _lightEstimate, &intensity);
        return intensity;
    }

    void LightEstimateNative::getColorCorrection(float *outCorrection) {
        ArLightEstimate_getColorCorrection(_session, _lightEstimate, outCorrection);
    }

    bool LightEstimateNative::isValid() {
        ArLightEstimateState state;
        ArLightEstimate_getState(_session, _lightEstimate, &state);
        if (state == AR_LIGHT_ESTIMATE_STATE_NOT_VALID) {
            return false;
        } else {
            return true;
        }
    }

#pragma mark - Image

    ImageNative::ImageNative(ArImage *arImage, ArSession *session) :
    _arImage(arImage),
    _session(session) {
    }

    ImageNative::~ImageNative() {
        ArImage_release(_arImage);
    }

    int32_t ImageNative::getWidth() {
        int32_t width;
        ArImage_getWidth(_session, _arImage, &width);
        return width;
    }

    int32_t ImageNative::getHeight() {
        int32_t height;
        ArImage_getHeight(_session, _arImage, &height);
        return height;
    }

    int32_t ImageNative::getFormat() {
        ArImageFormat format;
        ArImage_getFormat(_session, _arImage, &format);
        return (int32_t)format;
    }

    void ImageNative::getCropRect(int *outLeft, int *outRight, int *outBottom, int *outTop) {

        *outLeft = 0;
        *outRight = getWidth();
        *outBottom = getHeight();
        *outTop = 0;
    }

    int32_t ImageNative::getNumberOfPlanes() {
        int32_t numPlanes;
        ArImage_getNumberOfPlanes(_session, _arImage, &numPlanes);
        return numPlanes;
    }

    int32_t ImageNative::getPlanePixelStride(int planeIdx) {
        int32_t planePixelStride;
        ArImage_getPlanePixelStride(_session, _arImage, planeIdx, &planePixelStride);
        return planePixelStride;
    }

    int32_t ImageNative::getPlaneRowStride(int planeIdx) {
        int32_t planeRowStride;
        ArImage_getPlaneRowStride(_session, _arImage, planeIdx, &planeRowStride);
        return planeRowStride;
    }

    void ImageNative::getPlaneData(int planeIdx, const uint8_t **outData, int *outDataLength) {
        ArImage_getPlaneData(_session, _arImage, planeIdx, outData, outDataLength);
    }

    int64_t ImageNative::getTimestampNs() {
        int64_t timestampNs = 0;
        ArImage_getTimestamp(_session, _arImage, &timestampNs);
        return timestampNs;
    }

#pragma mark - Frame

    FrameNative::~FrameNative() {
        ArFrame_destroy(_frame);
    }

    void FrameNative::getViewMatrix(float *outMatrix) {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);
        ArCamera_getViewMatrix(_session, camera, outMatrix);
        ArCamera_release(camera);
    }

    void FrameNative::getCameraPose(float *outMatrix) {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);
        ArPose *pose;
        ArPose_create(_session, nullptr, &pose);
        ArCamera_getPose(_session, camera, pose);
        ArPose_getMatrix(_session, pose, outMatrix);
        ArPose_destroy(pose);
        ArCamera_release(camera);
    }

    void FrameNative::getProjectionMatrix(float near, float far, float *outMatrix) {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);
        float matrix[16];
        ArCamera_getProjectionMatrix(_session, camera, near, far, outMatrix);
        ArCamera_release(camera);
    }

    void FrameNative::getImageIntrinsics(float *outFx, float *outFy, float *outCx, float *outCy) {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);
        ArCameraIntrinsics *outIntrinsics;
        ArCameraIntrinsics_create(_session, &outIntrinsics);
        ArCamera_getImageIntrinsics(_session, camera, outIntrinsics);
        ArCameraIntrinsics_getFocalLength(_session, outIntrinsics, outFx, outFy);
        ArCameraIntrinsics_getPrincipalPoint(_session, outIntrinsics, outCx, outCy);
        ArCamera_release(camera);
        ArCameraIntrinsics_destroy(outIntrinsics);
    }

    void FrameNative::getImageDimensions(int *outWidth, int *outHeight) {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);
        ArCameraIntrinsics *intrinsics;
        ArCameraIntrinsics_create(_session, &intrinsics);
        ArCamera_getImageIntrinsics(_session, camera, intrinsics);
        int32_t width = 0, height = 0;
        ArCameraIntrinsics_getImageDimensions(_session, intrinsics, &width, &height);
        *outWidth = width;
        *outHeight = height;
        ArCamera_release(camera);
        ArCameraIntrinsics_destroy(intrinsics);
    }

    void FrameNative::getTextureIntrinsics(float *outFx, float *outFy, float *outCx, float *outCy,
                                           int *outWidth, int *outHeight) {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);
        ArCameraIntrinsics *intrinsics;
        ArCameraIntrinsics_create(_session, &intrinsics);
        ArCamera_getTextureIntrinsics(_session, camera, intrinsics);
        ArCameraIntrinsics_getFocalLength(_session, intrinsics, outFx, outFy);
        ArCameraIntrinsics_getPrincipalPoint(_session, intrinsics, outCx, outCy);
        int32_t width = 0, height = 0;
        ArCameraIntrinsics_getImageDimensions(_session, intrinsics, &width, &height);
        *outWidth = width;
        *outHeight = height;
        ArCamera_release(camera);
        ArCameraIntrinsics_destroy(intrinsics);
    }

    TrackingState FrameNative::getTrackingState() {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);

        ArTrackingState trackingState;
        ArCamera_getTrackingState(_session, camera, &trackingState);
        ArCamera_release(camera);

        if (trackingState == AR_TRACKING_STATE_PAUSED ||
            trackingState == AR_TRACKING_STATE_STOPPED) {
            return TrackingState::NotTracking;
        } else {
            return TrackingState::Tracking;
        }
    }

    TrackingFailureReason FrameNative::getTrackingFailureReason() {
        ArCamera *camera;
        ArFrame_acquireCamera(_session, _frame, &camera);

        ArTrackingFailureReason reason;
        ArCamera_getTrackingFailureReason(_session, camera, &reason);
        ArCamera_release(camera);

        if (reason == AR_TRACKING_FAILURE_REASON_NONE) {
            return TrackingFailureReason::None;
        } else if (reason == AR_TRACKING_FAILURE_REASON_BAD_STATE) {
            return TrackingFailureReason::BadState;
        } else if (reason == AR_TRACKING_FAILURE_REASON_EXCESSIVE_MOTION) {
            return TrackingFailureReason::ExcessiveMotion;
        } else if (reason == AR_TRACKING_FAILURE_REASON_INSUFFICIENT_LIGHT) {
            return TrackingFailureReason::InsufficientLight;
        } else if (reason == AR_TRACKING_FAILURE_REASON_INSUFFICIENT_FEATURES) {
            return TrackingFailureReason::InsufficientFeatures;
        } else {
            return TrackingFailureReason::None;
        }
    }

    void FrameNative::getLightEstimate(LightEstimate *outLightEstimate) {
        ArFrame_getLightEstimate(_session, _frame,
                                 ((LightEstimateNative *) outLightEstimate)->_lightEstimate);
    }

    bool FrameNative::getExposure(int64_t *outExposureNs, int32_t *outIso) {
        *outExposureNs = -1;
        *outIso = -1;
        ArImageMetadata *metadata = nullptr;
        if (ArFrame_acquireImageMetadata(_session, _frame, &metadata) != AR_SUCCESS || !metadata) {
            return false;
        }
        ArImageMetadata_const_entry entry;
        if (ArImageMetadata_getConstEntry(_session, metadata, ACAMERA_SENSOR_EXPOSURE_TIME, &entry) == AR_SUCCESS &&
            entry.count > 0) {
            *outExposureNs = entry.data.i64[0];
        }
        if (ArImageMetadata_getConstEntry(_session, metadata, ACAMERA_SENSOR_SENSITIVITY, &entry) == AR_SUCCESS &&
            entry.count > 0) {
            *outIso = entry.data.i32[0];
        }
        ArImageMetadata_release(metadata);
        return true;
    }

    int64_t FrameNative::getTimestampNs() {
        int64_t timestamp;
        ArFrame_getTimestamp(_session, _frame, &timestamp);
        return timestamp;
    }

    void FrameNative::getUpdatedAnchors(AnchorList *outList) {
        ArFrame_getUpdatedAnchors(_session, _frame, ((AnchorListNative *) outList)->_anchorList);
    }

    void FrameNative::getUpdatedTrackables(TrackableList *outList, TrackableType type) {
        if (type == TrackableType::Plane) {
            ArFrame_getUpdatedTrackables(_session, _frame, AR_TRACKABLE_PLANE,
                                         ((TrackableListNative *) outList)->_trackableList);
        } else if (type == TrackableType::Image) {
            ArFrame_getUpdatedTrackables(_session, _frame, AR_TRACKABLE_AUGMENTED_IMAGE,
                                         ((TrackableListNative *) outList)->_trackableList);
        }
    }

    bool FrameNative::hasDisplayGeometryChanged() {
        int changed;
        ArFrame_getDisplayGeometryChanged(_session, _frame, &changed);
        return (bool) changed;
    }

    void FrameNative::hitTest(float x, float y, HitResultList *outList) {
        ArFrame_hitTest(_session, _frame, x, y, ((HitResultListNative *) outList)->_hitResultList);
    }

    void FrameNative::hitTest(float px, float py, float pz, float qx, float qy, float qz, HitResultList *outList) {
        float origin[3] = { px, py, pz };
        float dest[3] = {qx, qy, qz};
        ArFrame_hitTestRay(_session, _frame, origin, dest, ((HitResultListNative *) outList)->_hitResultList);
    }

    void FrameNative::getBackgroundTexcoords(float *outTexcoords) {
        // BL, TL, BR, TR in VIEW_NORMALIZED ((0,0)=top-left, (1,1)=bottom-right)
        const float source[8] = {0.0f, 1.0f,  0.0f, 0.0f,  1.0f, 1.0f,  1.0f, 0.0f};
        ArFrame_transformCoordinates2d(_session, _frame, AR_COORDINATES_2D_VIEW_NORMALIZED,
                                       4, source, AR_COORDINATES_2D_TEXTURE_NORMALIZED, outTexcoords);
        // NaN output (common on first frame after camera switch, and always for front camera
        // Augmented Faces mode) is handled by the caller in updateARBackground().
    }

    PointCloud *FrameNative::acquirePointCloud() {
        ArPointCloud *cloud;
        ArFrame_acquirePointCloud(_session, _frame, &cloud);
        return new PointCloudNative(cloud, _session);
    }

    ImageRetrievalStatus FrameNative::acquireCameraImage(Image **outImage) {
        ArImage *arImage;
        ArStatus status = ArFrame_acquireCameraImage(_session, _frame, &arImage);
        if (status == AR_ERROR_INVALID_ARGUMENT) {
            return ImageRetrievalStatus::InvalidArgument;
        } else if (status == AR_ERROR_DEADLINE_EXCEEDED) {
            return ImageRetrievalStatus::DeadlineExceeded;
        } else if (status == AR_ERROR_RESOURCE_EXHAUSTED) {
            return ImageRetrievalStatus::ResourceExhausted;
        } else if (status == AR_ERROR_NOT_YET_AVAILABLE) {
            return ImageRetrievalStatus::NotYetAvailable;
        } else if (status == AR_SUCCESS) {
            *outImage = new ImageNative(arImage, _session);
            return ImageRetrievalStatus::Success;
        } else {
            return ImageRetrievalStatus::UnknownError;
        }
    }

    static const int64_t kMaxDepthImageAgeNs = 500000000;   // normally under 0.1 s

    ImageRetrievalStatus FrameNative::acquireDepthImage(Image **outImage) {
        ArImage *arImage = nullptr;
        ArStatus status = ArFrame_acquireDepthImage16Bits(_session, _frame, &arImage);

        // Log status for debugging
        if (status != AR_SUCCESS && status != AR_ERROR_NOT_YET_AVAILABLE) {
             __android_log_print(ANDROID_LOG_WARN, "ViroARCore",
                "acquireDepthImage failed: status=%d", (int)status);
        }

        if (status == AR_ERROR_INVALID_ARGUMENT) {
            return ImageRetrievalStatus::InvalidArgument;
        } else if (status == AR_ERROR_DEADLINE_EXCEEDED) {
            return ImageRetrievalStatus::DeadlineExceeded;
        } else if (status == AR_ERROR_RESOURCE_EXHAUSTED) {
            return ImageRetrievalStatus::ResourceExhausted;
        } else if (status == AR_ERROR_NOT_YET_AVAILABLE) {
            return ImageRetrievalStatus::NotYetAvailable;
        } else if (status == AR_SUCCESS && arImage != nullptr) {
            // Having lost tracking, ARCore can hand out the last image from before for seconds on end.
            int64_t depthTimestamp = 0;
            ArImage_getTimestamp(_session, arImage, &depthTimestamp);
            if (getTimestampNs() - depthTimestamp > kMaxDepthImageAgeNs) {
                ArImage_release(arImage);
                return ImageRetrievalStatus::NotYetAvailable;
            }
            *outImage = new ImageNative(arImage, _session);
            return ImageRetrievalStatus::Success;
        } else {
            return ImageRetrievalStatus::UnknownError;
        }
    }

    ImageRetrievalStatus FrameNative::acquireDepthConfidenceImage(Image **outImage) {
        ArImage *arImage = nullptr;
        ArStatus status = ArFrame_acquireRawDepthConfidenceImage(_session, _frame, &arImage);

        if (status == AR_ERROR_INVALID_ARGUMENT) {
            return ImageRetrievalStatus::InvalidArgument;
        } else if (status == AR_ERROR_DEADLINE_EXCEEDED) {
            return ImageRetrievalStatus::DeadlineExceeded;
        } else if (status == AR_ERROR_RESOURCE_EXHAUSTED) {
            return ImageRetrievalStatus::ResourceExhausted;
        } else if (status == AR_ERROR_NOT_YET_AVAILABLE) {
            return ImageRetrievalStatus::NotYetAvailable;
        } else if (status == AR_SUCCESS && arImage != nullptr) {
            *outImage = new ImageNative(arImage, _session);
            return ImageRetrievalStatus::Success;
        } else {
            return ImageRetrievalStatus::UnknownError;
        }
    }

    ImageRetrievalStatus FrameNative::acquireSemanticImage(Image **outImage) {
        // Check if semantic image acquisition is available in the ARCore C API
        // ArFrame_acquireSemanticImage was added in ARCore 1.40+
        // #if defined(AR_SEMANTIC_LABEL_SKY)
        ArImage *arImage = nullptr;
        ArStatus status = ArFrame_acquireSemanticImage(_session, _frame, &arImage);

        // Log all status values to help debug
        __android_log_print(ANDROID_LOG_DEBUG, "ViroARCore",
            "acquireSemanticImage: status=%d (0=SUCCESS, -1=NOT_YET_AVAILABLE)", (int)status);

        if (status == AR_ERROR_INVALID_ARGUMENT) {
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore", "acquireSemanticImage: AR_ERROR_INVALID_ARGUMENT");
            return ImageRetrievalStatus::InvalidArgument;
        } else if (status == AR_ERROR_DEADLINE_EXCEEDED) {
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore", "acquireSemanticImage: AR_ERROR_DEADLINE_EXCEEDED");
            return ImageRetrievalStatus::DeadlineExceeded;
        } else if (status == AR_ERROR_RESOURCE_EXHAUSTED) {
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore", "acquireSemanticImage: AR_ERROR_RESOURCE_EXHAUSTED");
            return ImageRetrievalStatus::ResourceExhausted;
        } else if (status == AR_ERROR_NOT_YET_AVAILABLE) {
            // This is expected during the first few frames after enabling semantic mode
            return ImageRetrievalStatus::NotYetAvailable;
        } else if (status == AR_SUCCESS && arImage != nullptr) {
            int width = 0, height = 0;
            ArImage_getWidth(_session, arImage, &width);
            ArImage_getHeight(_session, arImage, &height);
            __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                "acquireSemanticImage: SUCCESS (width=%d, height=%d)", width, height);
            *outImage = new ImageNative(arImage, _session);
            return ImageRetrievalStatus::Success;
        } else {
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore", "acquireSemanticImage: UnknownError (status=%d)", (int)status);
            return ImageRetrievalStatus::UnknownError;
        }
        // #else
        // // ARCore version does not support semantic image acquisition
        // return ImageRetrievalStatus::NotYetAvailable;
        // #endif
    }

    ImageRetrievalStatus FrameNative::acquireSemanticConfidenceImage(Image **outImage) {
        // Check if semantic confidence image acquisition is available in the ARCore C API
        // #if defined(AR_SEMANTIC_LABEL_SKY)
        ArImage *arImage = nullptr;
        ArStatus status = ArFrame_acquireSemanticConfidenceImage(_session, _frame, &arImage);

        if (status == AR_ERROR_INVALID_ARGUMENT) {
            return ImageRetrievalStatus::InvalidArgument;
        } else if (status == AR_ERROR_DEADLINE_EXCEEDED) {
            return ImageRetrievalStatus::DeadlineExceeded;
        } else if (status == AR_ERROR_RESOURCE_EXHAUSTED) {
            return ImageRetrievalStatus::ResourceExhausted;
        } else if (status == AR_ERROR_NOT_YET_AVAILABLE) {
            return ImageRetrievalStatus::NotYetAvailable;
        } else if (status == AR_SUCCESS && arImage != nullptr) {
            *outImage = new ImageNative(arImage, _session);
            return ImageRetrievalStatus::Success;
        } else {
            return ImageRetrievalStatus::UnknownError;
        }
        // #else
        // // ARCore version does not support semantic confidence image acquisition
        // return ImageRetrievalStatus::NotYetAvailable;
        // #endif
    }

    float FrameNative::getSemanticLabelFraction(SemanticLabel label) {
        // Check if semantic label fraction query is available in the ARCore C API
        // #if defined(AR_SEMANTIC_LABEL_SKY)
        float fraction = 0.0f;
        ArSemanticLabel arLabel = static_cast<ArSemanticLabel>(static_cast<int>(label));
        ArStatus status = ArFrame_getSemanticLabelFraction(_session, _frame, arLabel, &fraction);

        // Log status for first label to understand what ARCore is returning
        if (static_cast<int>(label) == 0) {
            __android_log_print(ANDROID_LOG_DEBUG, "ViroARCore",
                "getSemanticLabelFraction: status=%d (0=SUCCESS, -1=NOT_YET_AVAILABLE), fraction=%.4f",
                (int)status, fraction);
        }

        if (status == AR_SUCCESS) {
            // Log non-zero fractions for any label
            if (fraction > 0.0f) {
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                    "Semantic label %d has fraction: %.4f", (int)label, fraction);
            }
            return fraction;
        } else if (status == AR_ERROR_NOT_YET_AVAILABLE) {
            // This is expected during first few frames after enabling semantic mode
            return 0.0f;
        } else {
            // Log unexpected error statuses
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore",
                "ArFrame_getSemanticLabelFraction failed for label %d: status=%d",
                (int)label, (int)status);
        }
        return 0.0f;
        // #else
        // // ARCore version does not support semantic label fraction query
        // return 0.0f;
        // #endif
    }

#pragma mark - PointCloud

    PointCloudNative::~PointCloudNative() {
        ArPointCloud_release(_pointCloud);
    }

    const float *PointCloudNative::getPoints() {
        const float *points;
        ArPointCloud_getData(_session, _pointCloud, &points);
        return points;
    }

    int PointCloudNative::getNumPoints() {
        int numPoints;
        ArPointCloud_getNumberOfPoints(_session, _pointCloud, &numPoints);
        return numPoints;
    }

    const int * PointCloudNative::getPointIds() {
        const int* point_cloud_ids;
        ArPointCloud_getPointIds(_session, _pointCloud, &point_cloud_ids);
        return point_cloud_ids;
    }

#pragma mark - HitResultList

    HitResultListNative::~HitResultListNative() {
        ArHitResultList_destroy(_hitResultList);
    }

    void HitResultListNative::getItem(int index, HitResult *outResult) {
        ArHitResultList_getItem(_session, _hitResultList, index,
                                ((HitResultNative *) outResult)->_hitResult);
    }

    int HitResultListNative::size() {
        int size;
        ArHitResultList_getSize(_session, _hitResultList, &size);
        return size;
    }

#pragma mark - HitResult

    HitResultNative::~HitResultNative() {
        ArHitResult_destroy(_hitResult);
    }

    float HitResultNative::getDistance() {
        float distance;
        ArHitResult_getDistance(_session, _hitResult, &distance);
        return distance;
    }

    void HitResultNative::getPose(Pose *outPose) {
        ArHitResult_getHitPose(_session, _hitResult, ((PoseNative *) outPose)->_pose);
    }

    void HitResultNative::getTransform(float *outTransform) {
        ArPose *pose;
        ArPose_create(_session, nullptr, &pose);
        ArHitResult_getHitPose(_session, _hitResult, pose);
        ArPose_getMatrix(_session, pose, outTransform);
        ArPose_destroy(pose);
    }

    Trackable *HitResultNative::acquireTrackable() {
        ArTrackable *trackable;
        ArHitResult_acquireTrackable(_session, _hitResult, &trackable);

        ArTrackableType type;
        ArTrackable_getType(_session, trackable, &type);
        if (type == AR_TRACKABLE_PLANE) {
            return new PlaneNative(ArAsPlane(trackable), _session);
        } else {
            return nullptr;
        }
    }

    Anchor *HitResultNative::acquireAnchor() {
        ArAnchor *anchor;
        ArStatus status = ArHitResult_acquireNewAnchor(_session, _hitResult, &anchor);
        if (status == AR_SUCCESS) {
            return new AnchorNative(anchor, _session);
        } else {
            return nullptr;
        };
    }

// The largest CPU image a camera config may have: 1920×1080. See SessionNative.
static const int32_t kMaxCameraConfigArea = 1920 * 1080;

#pragma mark - Session

    SessionNative::SessionNative(void *applicationContext, JNIEnv *env) {
        ArSession_create(env, applicationContext, &_session);

        // Select the camera config with the highest CPU image resolution up to
        // 1920×1080, at a 30 fps target. The default is typically 640×480, which
        // produces too few SIFT features for reliable cross-platform cloud anchor
        // matching; 1080p is enough for them. Above it the CPU image costs more than
        // some mid-range phones (Galaxy A5x) can sustain, and their tracking paused
        // and resumed about ten times a second (viro#568), so it is not taken.
        ArCameraConfigFilter *filter = nullptr;
        ArCameraConfigFilter_create(_session, &filter);
        ArCameraConfigFilter_setTargetFps(_session, filter, AR_CAMERA_CONFIG_TARGET_FPS_30);

        ArCameraConfigList *configList = nullptr;
        ArCameraConfigList_create(_session, &configList);
        ArSession_getSupportedCameraConfigsWithFilter(_session, filter, configList);

        int32_t numConfigs = 0;
        ArCameraConfigList_getSize(_session, configList, &numConfigs);

        int bestIdx = -1;
        int32_t bestArea = 0;
        ArCameraConfig *tmpConfig = nullptr;
        ArCameraConfig_create(_session, &tmpConfig);

        for (int i = 0; i < numConfigs; ++i) {
            ArCameraConfigList_getItem(_session, configList, i, tmpConfig);
            int32_t w = 0, h = 0;
            ArCameraConfig_getImageDimensions(_session, tmpConfig, &w, &h);
            int32_t area = w * h;
            if (area <= kMaxCameraConfigArea && area > bestArea) {
                bestArea = area;
                bestIdx = i;
            }
            __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                "Camera config %d: CPU image %dx%d", i, w, h);
        }

        if (bestIdx >= 0) {
            ArCameraConfigList_getItem(_session, configList, bestIdx, tmpConfig);
            int32_t w = 0, h = 0;
            ArCameraConfig_getImageDimensions(_session, tmpConfig, &w, &h);
            ArStatus status = ArSession_setCameraConfig(_session, tmpConfig);
            __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                "Selected camera config %d: CPU image %dx%d (status=%d)",
                bestIdx, w, h, (int)status);
        }

        ArCameraConfig_destroy(tmpConfig);
        ArCameraConfigList_destroy(configList);
        ArCameraConfigFilter_destroy(filter);
    }

    void SessionNative::selectCameraConfig(bool frontFacing) {
        ArCameraConfigFilter *filter = nullptr;
        ArCameraConfigFilter_create(_session, &filter);

        ArCameraConfigFacingDirection dir = frontFacing
            ? AR_CAMERA_CONFIG_FACING_DIRECTION_FRONT
            : AR_CAMERA_CONFIG_FACING_DIRECTION_BACK;
        ArCameraConfigFilter_setFacingDirection(_session, filter, dir);
        if (!frontFacing) {
            ArCameraConfigFilter_setTargetFps(_session, filter, AR_CAMERA_CONFIG_TARGET_FPS_30);
        }

        ArCameraConfigList *configList = nullptr;
        ArCameraConfigList_create(_session, &configList);
        ArSession_getSupportedCameraConfigsWithFilter(_session, filter, configList);

        int32_t numConfigs = 0;
        ArCameraConfigList_getSize(_session, configList, &numConfigs);

        ArCameraConfig *tmpConfig = nullptr;
        ArCameraConfig_create(_session, &tmpConfig);

        // Front camera: pick first (usually only one config at 640x480).
        // Back camera: highest resolution up to 1920×1080 (same logic as initial session
        // setup). A config has to be set either way, or a switch back from the front camera
        // would stay on it, so with none that small the smallest is taken.
        int bestIdx = 0;
        if (!frontFacing) {
            int32_t bestArea = 0;
            int smallestIdx = 0;
            int32_t smallestArea = INT32_MAX;
            bool found = false;
            for (int i = 0; i < numConfigs; ++i) {
                ArCameraConfigList_getItem(_session, configList, i, tmpConfig);
                int32_t w = 0, h = 0;
                ArCameraConfig_getImageDimensions(_session, tmpConfig, &w, &h);
                if (w * h <= kMaxCameraConfigArea && w * h > bestArea) { bestArea = w * h; bestIdx = i; found = true; }
                if (w * h < smallestArea) { smallestArea = w * h; smallestIdx = i; }
            }
            if (!found) { bestIdx = smallestIdx; }
        }
        if (numConfigs > 0) {
            ArCameraConfigList_getItem(_session, configList, bestIdx, tmpConfig);
            int32_t w = 0, h = 0;
            ArCameraConfig_getImageDimensions(_session, tmpConfig, &w, &h);
            ArStatus status = ArSession_setCameraConfig(_session, tmpConfig);
            __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                "selectCameraConfig: %s camera %dx%d (status=%d)",
                frontFacing ? "FRONT" : "BACK", w, h, (int)status);
        } else {
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore",
                "selectCameraConfig: no %s camera configs available",
                frontFacing ? "front" : "back");
        }

        ArCameraConfig_destroy(tmpConfig);
        ArCameraConfigList_destroy(configList);
        ArCameraConfigFilter_destroy(filter);
    }

    SessionNative::~SessionNative() {
        ArSession_destroy(_session);
    }

    ConfigStatus SessionNative::configure(Config *config) {
        ArStatus status = ArSession_configure(_session, ((ConfigNative *) config)->_config);
        if (status == AR_SUCCESS) {
            return ConfigStatus::Success;
        } else if (status == AR_ERROR_UNSUPPORTED_CONFIGURATION) {
            return ConfigStatus::UnsupportedConfiguration;
        } else if (status == AR_ERROR_SESSION_NOT_PAUSED) {
            return ConfigStatus::SessionNotPaused;
        }
        return ConfigStatus::UnsupportedConfiguration;
    }

    void SessionNative::setDepthMode(DepthMode depthMode) {
        ArConfig *config;
        ArConfig_create(_session, &config);
        ArSession_getConfig(_session, config);
        ArConfig_setDepthMode(_session, config,
                              depthMode == DepthMode::Disabled ? AR_DEPTH_MODE_DISABLED :
                              depthMode == DepthMode::RawDepthOnly ? AR_DEPTH_MODE_RAW_DEPTH_ONLY :
                              AR_DEPTH_MODE_AUTOMATIC);
        ArSession_configure(_session, config);
        ArConfig_destroy(config);
    }

    void
    SessionNative::setDisplayGeometry(int rotation, int width, int height) {
        ArSession_setDisplayGeometry(_session, rotation, width, height);
    }

    void SessionNative::setCameraTextureName(int32_t textureId) {
        ArSession_setCameraTextureName(_session, textureId);
    }

    void SessionNative::pause() {
        ArSession_pause(_session);
    }

    void SessionNative::resume() {
        ArSession_resume(_session);
    }

    void SessionNative::update(Frame *frame) {
        ArSession_update(_session, ((FrameNative *) frame)->_frame);
    }

    Config *
    SessionNative::createConfig(LightingMode lightingMode, PlaneFindingMode planeFindingMode,
                                UpdateMode updateMode, CloudAnchorMode cloudAnchorMode, FocusMode focusMode,
                                DepthMode depthMode, SemanticMode semanticMode, GeospatialMode geospatialMode) {
        ArConfig *config;
        ArConfig_create(_session, &config);

        // Set light estimation mode
        ArLightEstimationMode arLightingMode;
        switch (lightingMode) {
            case LightingMode::Disabled: {
                arLightingMode = AR_LIGHT_ESTIMATION_MODE_DISABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore lighting mode: DISABLED");
                break;
            }
            case LightingMode::AmbientIntensity: {
                arLightingMode = AR_LIGHT_ESTIMATION_MODE_AMBIENT_INTENSITY;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore lighting mode: AMBIENT_INTENSITY");
                break;
            }
            case LightingMode::EnvironmentalHDR: {
                arLightingMode = AR_LIGHT_ESTIMATION_MODE_ENVIRONMENTAL_HDR;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore lighting mode: ENVIRONMENTAL_HDR");
                break;
            }
        }
        ArConfig_setLightEstimationMode(_session, config, arLightingMode);

        // Set plane finding mode
        ArPlaneFindingMode arPlaneFindingMode;
        switch (planeFindingMode) {
            case PlaneFindingMode::Disabled:
                arPlaneFindingMode = AR_PLANE_FINDING_MODE_DISABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore plane mode: DISABLED");
                break;
            case PlaneFindingMode::Horizontal:
                arPlaneFindingMode = AR_PLANE_FINDING_MODE_HORIZONTAL;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore plane mode: HORIZONTAL");
                break;
            case PlaneFindingMode::HorizontalAndVertical:
                arPlaneFindingMode = AR_PLANE_FINDING_MODE_HORIZONTAL_AND_VERTICAL;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore plane mode: HORIZONTAL_AND_VERTICAL");
                break;
            case PlaneFindingMode::Vertical:
                arPlaneFindingMode = AR_PLANE_FINDING_MODE_VERTICAL;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore plane mode: VERTICAL");
                break;
        }
        ArConfig_setPlaneFindingMode(_session, config, arPlaneFindingMode);
        __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "ArConfig_setPlaneFindingMode called with mode: %d", arPlaneFindingMode);

        // Set update mode
        ArUpdateMode arUpdateMode;
        switch (updateMode) {
            case UpdateMode::Blocking: {
                arUpdateMode = AR_UPDATE_MODE_BLOCKING;
                break;
            }
            case UpdateMode::LatestCameraImage: {
                arUpdateMode = AR_UPDATE_MODE_LATEST_CAMERA_IMAGE;
                break;
            }
        }
        ArConfig_setUpdateMode(_session, config, arUpdateMode);

        // Set cloud anchor mode
        ArCloudAnchorMode arCloudAnchorMode;
        switch (cloudAnchorMode) {
            case CloudAnchorMode::Disabled:
                arCloudAnchorMode = AR_CLOUD_ANCHOR_MODE_DISABLED;
                break;
            case CloudAnchorMode::Enabled:
                arCloudAnchorMode = AR_CLOUD_ANCHOR_MODE_ENABLED;
                break;
        }
        ArConfig_setCloudAnchorMode(_session, config, arCloudAnchorMode);

        // Set Camera focus mode
        ArFocusMode  arFocusMode;
        switch (focusMode) {
            case FocusMode::FIXED_FOCUS:
                arFocusMode = AR_FOCUS_MODE_FIXED;
                break;
            case FocusMode::AUTO_FOCUS:
                arFocusMode = AR_FOCUS_MODE_AUTO;
                break;
        }
        ArConfig_setFocusMode(_session, config, arFocusMode);

        // Set depth mode (ARCore 1.8+)
        ArDepthMode arDepthMode;
        switch (depthMode) {
            case DepthMode::Disabled:
                arDepthMode = AR_DEPTH_MODE_DISABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore depth mode: DISABLED");
                break;
            case DepthMode::Automatic:
                arDepthMode = AR_DEPTH_MODE_AUTOMATIC;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore depth mode: AUTOMATIC");
                break;
            case DepthMode::RawDepthOnly:
                arDepthMode = AR_DEPTH_MODE_RAW_DEPTH_ONLY;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore depth mode: RAW_DEPTH_ONLY");
                break;
        }
        ArConfig_setDepthMode(_session, config, arDepthMode);

        // Set semantic mode (ARCore 1.20+)
        ArSemanticMode arSemanticMode;
        switch (semanticMode) {
            case SemanticMode::Disabled:
                arSemanticMode = AR_SEMANTIC_MODE_DISABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore semantic mode: DISABLED");
                break;
            case SemanticMode::Enabled:
                arSemanticMode = AR_SEMANTIC_MODE_ENABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore semantic mode: ENABLED");
                break;
        }
        ArConfig_setSemanticMode(_session, config, arSemanticMode);

        // Set geospatial mode (ARCore 1.31+)
        ArGeospatialMode arGeospatialMode;
        switch (geospatialMode) {
            case GeospatialMode::Disabled:
                arGeospatialMode = AR_GEOSPATIAL_MODE_DISABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore geospatial mode: DISABLED");
                break;
            case GeospatialMode::Enabled:
                arGeospatialMode = AR_GEOSPATIAL_MODE_ENABLED;
                __android_log_print(ANDROID_LOG_INFO, "ViroARCore", "Setting ARCore geospatial mode: ENABLED");
                break;
        }
        ArConfig_setGeospatialMode(_session, config, arGeospatialMode);

        return new ConfigNative(config, _session);
    }

    bool SessionNative::isDepthModeSupported(DepthMode depthMode) {
        ArDepthMode arDepthMode;
        switch (depthMode) {
            case DepthMode::Disabled:
                return true;  // Always supported
            case DepthMode::Automatic:
                arDepthMode = AR_DEPTH_MODE_AUTOMATIC;
                break;
            case DepthMode::RawDepthOnly:
                arDepthMode = AR_DEPTH_MODE_RAW_DEPTH_ONLY;
                break;
        }

        int32_t isSupported = 0;
        ArSession_isDepthModeSupported(_session, arDepthMode, &isSupported);

        __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                          "Depth mode %d supported: %s",
                          (int)depthMode,
                          isSupported ? "YES" : "NO");

        return isSupported != 0;
    }

    bool SessionNative::isSemanticModeSupported(SemanticMode semanticMode) {
        ArSemanticMode arSemanticMode;
        switch (semanticMode) {
            case SemanticMode::Disabled:
                return true;  // Always supported
            case SemanticMode::Enabled:
                arSemanticMode = AR_SEMANTIC_MODE_ENABLED;
                break;
        }

        int32_t isSupported = 0;
        ArSession_isSemanticModeSupported(_session, arSemanticMode, &isSupported);

        __android_log_print(ANDROID_LOG_INFO, "ViroARCore",
                          "Semantic mode %d supported: %s",
                          (int)semanticMode,
                          isSupported ? "YES" : "NO");

        return isSupported != 0;
    }

    bool SessionNative::isGeospatialModeSupported(GeospatialMode mode) {
        int supported = 0;
        ArGeospatialMode arMode = (mode == GeospatialMode::Enabled) ? AR_GEOSPATIAL_MODE_ENABLED : AR_GEOSPATIAL_MODE_DISABLED;
        ArSession_isGeospatialModeSupported(_session, arMode, &supported);
        return supported != 0;
    }

    TrackingState SessionNative::getEarthTrackingState() {
        ArEarth *earth = nullptr;
        ArSession_acquireEarth(_session, &earth);
        if (earth == nullptr) {
            return TrackingState::Stopped;
        }

        ArTrackingState trackingState;
        ArTrackable_getTrackingState(_session, (ArTrackable *)earth, &trackingState);
        ArTrackable_release((ArTrackable *)earth);

        switch (trackingState) {
            case AR_TRACKING_STATE_TRACKING:
                return TrackingState::Tracking;
            case AR_TRACKING_STATE_PAUSED:
                return TrackingState::Paused;
            case AR_TRACKING_STATE_STOPPED:
            default:
                return TrackingState::Stopped;
        }
    }

    bool SessionNative::getCameraGeospatialPose(GeospatialPoseData *outPose) {
        ArEarth *earth = nullptr;
        ArSession_acquireEarth(_session, &earth);
        if (earth == nullptr) {
            return false;
        }

        ArTrackingState trackingState;
        ArTrackable_getTrackingState(_session, (ArTrackable *)earth, &trackingState);
        if (trackingState != AR_TRACKING_STATE_TRACKING) {
            ArTrackable_release((ArTrackable *)earth);
            return false;
        }

        ArGeospatialPose *pose = nullptr;
        ArGeospatialPose_create(_session, &pose);
        
        ArEarth_getCameraGeospatialPose(_session, earth, pose);
        
        ArGeospatialPose_getLatitudeLongitude(_session, pose, &outPose->latitude, &outPose->longitude);
        ArGeospatialPose_getAltitude(_session, pose, &outPose->altitude);
        ArGeospatialPose_getEastUpSouthQuaternion(_session, pose, outPose->quaternion);
        ArGeospatialPose_getHeading(_session, pose, &outPose->heading);
        ArGeospatialPose_getHorizontalAccuracy(_session, pose, &outPose->horizontalAccuracy);
        ArGeospatialPose_getVerticalAccuracy(_session, pose, &outPose->verticalAccuracy);
        ArGeospatialPose_getOrientationYawAccuracy(_session, pose, &outPose->orientationYawAccuracy);
        
        ArGeospatialPose_destroy(pose);
        ArTrackable_release((ArTrackable *)earth);
        return true;
    }

    Anchor *SessionNative::createGeospatialAnchor(double latitude, double longitude, double altitude, float qx, float qy, float qz, float qw) {
        ArEarth *earth = nullptr;
        ArSession_acquireEarth(_session, &earth);
        if (earth == nullptr) return nullptr;

        ArAnchor *arAnchor = nullptr;
        float quaternion[4] = {qx, qy, qz, qw};
        ArStatus status = ArEarth_acquireNewAnchor(_session, earth, latitude, longitude, altitude, quaternion, &arAnchor);
        ArTrackable_release((ArTrackable *)earth);

        if (status != AR_SUCCESS) return nullptr;
        return new AnchorNative(arAnchor, _session);
    }

    void SessionNative::createTerrainAnchor(double latitude, double longitude, double altitude, float qx, float qy, float qz, float qw,
                                            std::function<void(Anchor *anchor)> onSuccess,
                                            std::function<void(std::string error)> onFailure) {
        ArEarth *earth = nullptr;
        ArSession_acquireEarth(_session, &earth);
        if (earth == nullptr) {
            onFailure("Failed to acquire Earth");
            return;
        }

        TerrainAnchorCallbackData *data = new TerrainAnchorCallbackData{onSuccess, onFailure, _session};
        float quaternion[4] = {qx, qy, qz, qw};
        
        ArResolveAnchorOnTerrainFuture *future = nullptr;
        ArStatus status = ArEarth_resolveAnchorOnTerrainAsync(_session, earth, latitude, longitude, altitude, quaternion, data, terrainAnchorCallback, &future);
        
        ArTrackable_release((ArTrackable *)earth);
        
        if (status != AR_SUCCESS) {
            delete data;
            onFailure("Failed to start terrain anchor resolution: " + std::to_string(status));
        }
        if (future) {
            ArFuture_release(ArAsFuture(future));
        }
    }

    void SessionNative::createRooftopAnchor(double latitude, double longitude, double altitude, float qx, float qy, float qz, float qw,
                                            std::function<void(Anchor *anchor)> onSuccess,
                                            std::function<void(std::string error)> onFailure) {
        ArEarth *earth = nullptr;
        ArSession_acquireEarth(_session, &earth);
        if (earth == nullptr) {
            onFailure("Failed to acquire Earth");
            return;
        }

        RooftopAnchorCallbackData *data = new RooftopAnchorCallbackData{onSuccess, onFailure, _session};
        float quaternion[4] = {qx, qy, qz, qw};
        
        ArResolveAnchorOnRooftopFuture *future = nullptr;
        ArStatus status = ArEarth_resolveAnchorOnRooftopAsync(_session, earth, latitude, longitude, altitude, quaternion, data, rooftopAnchorCallback, &future);
        
        ArTrackable_release((ArTrackable *)earth);
        
        if (status != AR_SUCCESS) {
            delete data;
            onFailure("Failed to start rooftop anchor resolution: " + std::to_string(status));
        }
        if (future) {
            ArFuture_release(ArAsFuture(future));
        }
    }

    void SessionNative::checkVpsAvailability(double latitude, double longitude,
                                             std::function<void(VPSAvailability)> callback) {
        if (!_session) {
            if (callback) {
                callback(VPSAvailability::Unknown);
            }
            return;
        }

        VpsAvailabilityCallbackData *data = new VpsAvailabilityCallbackData{callback};
        ArVpsAvailabilityFuture *future = nullptr;
        ArStatus status = ArSession_checkVpsAvailabilityAsync(_session, latitude, longitude, data, vpsAvailabilityCallback, &future);

        if (status != AR_SUCCESS) {
            delete data;
            __android_log_print(ANDROID_LOG_WARN, "ViroARCore", "Failed to check VPS availability: %d", status);
            if (callback) {
                callback(VPSAvailability::Unknown);
            }
        }
        if (future) {
            ArFuture_release(ArAsFuture(future));
        }
    }

    AugmentedImageDatabase *SessionNative::createAugmentedImageDatabase() {
        ArAugmentedImageDatabase *database;
        ArAugmentedImageDatabase_create(_session, &database);

        return new AugmentedImageDatabaseNative(database, _session);
    }

    AugmentedImageDatabase *SessionNative::createAugmentedImageDatabase(uint8_t* raw_buffer, int64_t size) {
        ArAugmentedImageDatabase *database;

        ArStatus status = ArAugmentedImageDatabase_deserialize(_session, raw_buffer, size, &database);

        if (status != AR_SUCCESS) {
            pinfo("[Viro] Failed to load AugmentedImageDatabase, error: %d", status);
        }

        return new AugmentedImageDatabaseNative(database, _session);
    }

    Pose *SessionNative::createPose() {
        ArPose *pose;
        ArPose_create(_session, nullptr, &pose);
        return new PoseNative(pose, _session);
    }

    Pose *SessionNative::createPose(float px, float py, float pz, float qx, float qy, float qz, float qw) {
        ArPose *pose;
        float poseRaw[7] = { qx, qy, qz, qw, px, py, pz };
        ArPose_create(_session, poseRaw, &pose);
        return new PoseNative(pose, _session);
    }

    AnchorList *SessionNative::createAnchorList() {
        ArAnchorList *list;
        ArAnchorList_create(_session, &list);
        return new AnchorListNative(list, _session);
    }

    TrackableList *SessionNative::createTrackableList() {
        ArTrackableList *list;
        ArTrackableList_create(_session, &list);
        return new TrackableListNative(list, _session);
    }

    HitResultList *SessionNative::createHitResultList() {
        ArHitResultList *list;
        ArHitResultList_create(_session, &list);
        return new HitResultListNative(list, _session);
    }

    LightEstimate *SessionNative::createLightEstimate() {
        ArLightEstimate *estimate;
        ArLightEstimate_create(_session, &estimate);
        return new LightEstimateNative(estimate, _session);
    }

    HitResult *SessionNative::createHitResult() {
        ArHitResult *result;
        ArHitResult_create(_session, &result);
        return new HitResultNative(result, _session);
    }

    Frame *SessionNative::createFrame() {
        ArFrame *frame;
        ArFrame_create(_session, &frame);
        return new FrameNative(frame, _session);
    }

    Anchor *SessionNative::acquireNewAnchor(const Pose *pose) {
        ArAnchor *anchor;
        ArStatus status = ArSession_acquireNewAnchor(_session, ((PoseNative *)pose)->_pose, &anchor);
        if (status == AR_SUCCESS) {
            return new AnchorNative(anchor, _session);
        } else {
            return nullptr;
        };
    }

    Anchor *SessionNative::hostAndAcquireNewCloudAnchor(const Anchor *anchor, AnchorAcquireStatus *status_v) {
        ArAnchor *cloudAnchor;
        ArStatus status = ArSession_hostAndAcquireNewCloudAnchor(_session, ((AnchorNative *) anchor)->_anchor,
                                                                 &cloudAnchor);
        if (status == AR_SUCCESS) {
            *status_v = AnchorAcquireStatus::Success;
            return new AnchorNative(cloudAnchor, _session);
        } else {
            *status_v = convertAnchorStatus(status);
            return nullptr;
        };
    }

    Anchor *SessionNative::hostAndAcquireNewCloudAnchorWithTtl(const Anchor *anchor, int ttlDays, AnchorAcquireStatus *status_v) {
        ArAnchor *cloudAnchor;
        ArStatus status = ArSession_hostAndAcquireNewCloudAnchorWithTtl(_session, ((AnchorNative *) anchor)->_anchor,
                                                                         ttlDays, &cloudAnchor);
        if (status == AR_SUCCESS) {
            *status_v = AnchorAcquireStatus::Success;
            return new AnchorNative(cloudAnchor, _session);
        } else {
            *status_v = convertAnchorStatus(status);
            return nullptr;
        };
    }

    Anchor *SessionNative::resolveAndAcquireNewCloudAnchor(const char *anchorId, AnchorAcquireStatus *status_v) {
        ArAnchor *cloudAnchor;
        ArStatus status = ArSession_resolveAndAcquireNewCloudAnchor(_session, anchorId, &cloudAnchor);
        if (status == AR_SUCCESS) {
            *status_v = AnchorAcquireStatus::Success;
            return new AnchorNative(cloudAnchor, _session);
        } else {
            *status_v = convertAnchorStatus(status);
            return nullptr;
        };
    }

}