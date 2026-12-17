//
//  VROARSessionARCore.h
//  ViroKit
//
//  Copyright © 2018 Viro Media. All rights reserved.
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

#ifndef VROARSessionARCore_h
#define VROARSessionARCore_h

#include <mutex>
#include <jni.h>
#include "VROARSession.h"
#include "VROARFrameARCore.h"
#include "VROARAnchorARCore.h"
#include "VROViewport.h"
#include "VROOpenGL.h"
#include "ARCore_API.h"
#include <map>
#include <vector>
#include <VROCameraTexture.h>
#include <VROARPlaneAnchor.h>
#include <VROARImageAnchor.h>
#include <VROARImageDatabase.h>

enum class VROARDisplayRotation {
    R0,
    R90,
    R180,
    R270
};

class VRODriverOpenGL;
class VROCloudAnchorProviderARCore;
class VROCloudAnchorProviderReactVision;
namespace ReactVisionCCA { class RVCCAGeospatialProvider; }

/*
 The size of the camera image ARCore hands to the CPU. It does not change the camera background,
 which draws the GPU texture. Auto is 640x480 until something that needs more starts: the
 ReactVision cloud anchor provider, a VPS query, a camera image listener or a recording.
 */
enum class VROCameraImageResolution {
    Auto = 0,
    High = 1,
    Low  = 2
};

class VROARSessionARCore : public VROARSession,
                           public std::enable_shared_from_this<VROARSessionARCore> {
public:
    
    VROARSessionARCore(std::shared_ptr<VRODriverOpenGL> driver);
    virtual ~VROARSessionARCore();

    void setTrackingType(VROTrackingType type) {}
    void run();
    void pause();
    bool isReady() const;
    void resetSession(bool resetTracking, bool removeAnchors);

    /*
     Configure this ARCore session with the given modes. Returns true if supported.
     */
    bool configure(arcore::LightingMode lightingMode, arcore::PlaneFindingMode planeFindingMode,
                   arcore::UpdateMode updateMode, arcore::CloudAnchorMode cloudAnchorMode,
                   arcore::DepthMode depthMode, arcore::SemanticMode semanticMode,
                   arcore::GeospatialMode geospatialMode);
    
    void setScene(std::shared_ptr<VROScene> scene);
    void setDelegate(std::shared_ptr<VROARSessionDelegate> delegate);
    bool setAnchorDetection(std::set<VROAnchorDetection> types);
    void setCloudAnchorProvider(VROCloudAnchorProvider provider);

    /*
     Configure the ReactVision backend credentials, then activate the ReactVision
     cloud anchor provider. Nothing reads the manifest here: the caller passes what
     it found, empty strings included. The key and project id may be empty while a
     VROReactVisionAuth session exists; the geospatial provider still needs both.
     */
    void setReactVisionConfig(const std::string &apiKey, const std::string &projectId,
                              const std::string &endpoint = "");

    /*
     True when a ReactVision request could authenticate: a VROReactVisionAuth
     session or the key from setReactVisionConfig(). Checked per request, so a
     cleared session fails fast instead of sending unauthenticated requests.
     */
    bool rvHasCredentials() const;

    /*
     Update the cached GPS pose used by getCameraGeospatialPose() when the
     ReactVision geospatial provider is active. Called from Java via JNI each
     time the Android LocationManager delivers a new fix.
     */
    void setLastKnownLocation(double lat, double lng, double alt,
                              double horizAcc, double vertAcc,
                              double heading, double headingAcc);
    void getLastKnownLocation(double& lat, double& lng, double& alt) const;
    /*
     Compass bearing of the back camera's forward axis, which recordings write
     as their heading; a negative accuracy means no valid bearing. Kept apart
     from the geospatial pose's heading, which GPS anchor placement uses.
     */
    void setCameraHeading(double heading, double headingAcc);
    /*
     The latest GPS position and camera-forward bearing, for the keyframe
     collector's setKeyframeLocation(). has* are false when there is none.
     */
    void getKeyframeGeo(bool &hasGps, double &lat, double &lng,
                        bool &hasHeading, double &heading) const;
    // Bumped every setLastKnownLocation() call, read by
    // recordFrameForRecording() to attach a `gps` field only to the next
    // recorded pose after a genuinely fresh fix, not to every one. 0 means
    // "never set" — getLastKnownLocation()'s callers can't tell "never" apart
    // from a real (0,0) fix, but this counter only needs "did it change".
    int getGpsFixSeq() const { return _gpsFixSeq; }
    void setAutofocus(bool enabled);
    bool isCameraAutoFocusEnabled();

    /*
     Set the camera image resolution. A change while the session is running pauses and resumes
     ARCore. Low holds even for cloud anchors, which then find fewer features; a recording
     always gets the high resolution.
     */
    void setCameraImageResolution(VROCameraImageResolution resolution);

    /*
     Called when something that reads the camera image starts. Raises an Auto session to the high
     resolution, where it stays: dropping back would pause ARCore again.
     */
    void requireHighResolutionImage();

    /*
     Goes up each time another camera config is selected. Its texture can have another aspect
     ratio, so the camera background has to read its texture coordinates again.
     */
    int getCameraConfigGeneration() const { return _cameraConfigGeneration; }

    bool isDepthModeEnabled() const { return _depthMode != arcore::DepthMode::Disabled; }
    bool isSemanticModeEnabled() const { return _semanticMode != arcore::SemanticMode::Disabled; }

    /*
     This function loads the ARCore AugmentedImageDatabase from the given database by overwriting
     the existing one and then adding any individually added targets (from addARImageTarget).
     */
    void loadARImageDatabase(std::shared_ptr<VROARImageDatabase> arImageDatabase);
    void unloadARImageDatabase();
    void addARImageTarget(std::shared_ptr<VROARImageTarget> target);
    void removeARImageTarget(std::shared_ptr<VROARImageTarget> target);

    void addARObjectTarget(std::shared_ptr<VROARObjectTarget> target) {
        // no-op
    }

    void removeARObjectTarget(std::shared_ptr<VROARObjectTarget> target) {
        // no-op
    }


    void addAnchor(std::shared_ptr<VROARAnchor> anchor);
    void removeAnchor(std::shared_ptr<VROARAnchor> anchor);
    void updateAnchor(std::shared_ptr<VROARAnchor> anchor);
    void hostCloudAnchor(std::shared_ptr<VROARAnchor> anchor,
                         int ttlDays,
                         std::function<void(std::shared_ptr<VROARAnchor>)> onSuccess,
                         std::function<void(std::string error)> onFailure);
    void resolveCloudAnchor(std::string cloudAnchorId,
                            std::function<void(std::shared_ptr<VROARAnchor> anchor)> onSuccess,
                            std::function<void(std::string error)> onFailure);
    bool getCloudAnchorStatus(std::string &message, float &progress) override;

    std::unique_ptr<VROARFrame> &updateFrame();
    std::unique_ptr<VROARFrame> &getLastFrame();
    std::shared_ptr<VROTexture> getCameraBackgroundTexture();
    
    void setViewport(VROViewport viewport);
    void setOrientation(VROCameraOrientation orientation);
    void setWorldOrigin(VROMatrix4f relativeTransform);

    void setNumberOfTrackedImages(int numImages) {
        // no-op (only iOS 12+)
    }


    void setVideoQuality(VROVideoQuality quality) {
        // no-op on Android
    }

    void setVisionModel(std::shared_ptr<VROVisionModel> visionModel) {
        // no-op on Android
    }

    /*
     Occlusion support.
     */
    void setOcclusionMode(VROOcclusionMode mode) override;
    bool isOcclusionSupported() const override;
    void onWorldMeshEnabled(bool enabled) override;
    void setDepthCaptureEnabled(bool enabled) override;
    void setFrontCameraEnabled(bool enabled);
    bool isFrontCameraEnabled() const { return _frontCameraEnabled; }

    /*
     Collect triangulated plane mesh data from all currently tracked ARCore planes.
     Appends world-space vertices and indices into the provided vectors.
     Called from VROARFrameARCore::generatePlaneMesh() on the render thread.
     */
    void collectPlaneMeshData(std::vector<VROVector3f>& vertices,
                              std::vector<int>& indices) const;
    bool isOcclusionModeSupported(VROOcclusionMode mode) const override;

    /*
     Geospatial API.
     */
    void setGeospatialAnchorProvider(VROGeospatialAnchorProvider provider) override;
    bool isGeospatialModeSupported() const override;
    void setGeospatialModeEnabled(bool enabled) override;
    VROEarthTrackingState getEarthTrackingState() const override;
    VROGeospatialPose getCameraGeospatialPose() const override;
    void checkVPSAvailability(double latitude, double longitude,
                              std::function<void(VROVPSAvailability)> callback) override;
    void createGeospatialAnchor(double latitude, double longitude, double altitude,
                                VROQuaternion quaternion,
                                std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                std::function<void(std::string error)> onFailure) override;
    void resolveGeospatialAnchor(const std::string& platformUuid, VROQuaternion quaternion,
                                  std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                                  std::function<void(std::string error)> onFailure) override;
    void hostGeospatialAnchor(double latitude, double longitude, double altitude,
                               const std::string& altitudeMode,
                               std::function<void(std::string platformUuid)> onSuccess,
                               std::function<void(std::string error)> onFailure) override;
    void createTerrainAnchor(double latitude, double longitude, double altitudeAboveTerrain,
                             VROQuaternion quaternion,
                             std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                             std::function<void(std::string error)> onFailure) override;
    void createRooftopAnchor(double latitude, double longitude, double altitudeAboveRooftop,
                             VROQuaternion quaternion,
                             std::function<void(std::shared_ptr<VROGeospatialAnchor>)> onSuccess,
                             std::function<void(std::string error)> onFailure) override;
    void removeGeospatialAnchor(std::shared_ptr<VROGeospatialAnchor> anchor) override;
    void rvGetGeospatialAnchor(const std::string& anchorId,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvFindNearbyGeospatialAnchors(double lat, double lng, double radius, int limit,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvUpdateGeospatialAnchor(const std::string& anchorId,
        const std::string& sceneAssetId, const std::string& sceneId, const std::string& name,
        const std::string& userAssetId,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvUploadAsset(const std::string& filePath, const std::string& assetType,
        const std::string& fileName, const std::string& appUserId,
        std::function<void(bool, std::string, std::string, std::string)> callback) override;
    void rvDeleteGeospatialAnchor(const std::string& anchorId,
        std::function<void(bool, std::string)> callback) override;
    void rvListGeospatialAnchors(int limit, int offset,
        std::function<void(bool, std::string, std::string)> callback) override;

    // Cloud anchor management
    void rvStartScan() override;
    void rvCancelOperations() override;
    std::string rvGetScanStatusJson() override;
    std::string rvGetScanDiagnosticsJson() override;
    void rvFinishScan(int ttlDays,
        std::function<void(bool, std::string, std::string, std::string)> callback) override;
    void rvGetCloudAnchor(const std::string& anchorId,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvListCloudAnchors(int limit, int offset,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvUpdateCloudAnchor(const std::string& anchorId, const std::string& name,
        const std::string& description, bool isPublic,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvDeleteCloudAnchor(const std::string& anchorId,
        std::function<void(bool, std::string)> callback) override;
    void rvFindNearbyCloudAnchors(double lat, double lng, double radius, int limit,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvAttachAssetToCloudAnchor(const std::string& anchorId, const std::string& fileUrl,
        int64_t fileSize, const std::string& name, const std::string& assetType,
        const std::string& externalUserId,
        std::function<void(bool, std::string)> callback) override;
    void rvRemoveAssetFromCloudAnchor(const std::string& anchorId, const std::string& assetId,
        std::function<void(bool, std::string)> callback) override;
    void rvTrackCloudAnchorResolution(const std::string& anchorId, bool success,
        double confidence, int matchCount, int inlierCount, int processingTimeMs,
        const std::string& platform, const std::string& externalUserId,
        std::function<void(bool, std::string)> callback) override;
    void rvGetProject(const std::string& projectId,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvGetScene(const std::string& sceneId,
        std::function<void(bool, std::string, std::string)> callback) override;
    void rvGetSceneAssets(const std::string& sceneId,
        std::function<void(bool, std::string, std::string)> callback) override;

    // Continuous VPS map localisation against a downloaded .rvmap
    bool rvLoadVPSMap(const std::string& rvmapBytes) override;
    void rvUnloadVPSMap() override;
    bool rvIsVPSMapLoaded() override;
    std::string rvGetVPSLocalizationJson() override;
    bool rvGetVPSWorldFromMap(VROMatrix4f &T_world_map) const override;
    bool rvStartVPSServerSession() override;
    void rvStopVPSServerSession() override;
    bool rvReportVPSServerFix(const VROMatrix4f &T_world_cam, const VROMatrix4f &T_map_cam,
                              int inliers) override;

    /*
     * Scene Semantics API.
     */
    bool isSemanticModeSupported() const override;
    void setSemanticModeEnabled(bool enabled) override;

    /*
     AR Session Recording API. MediaCodec/MediaMuxer/SensorManager/file I/O
     all live in Java (com.viro.core.internal.ARSessionRecorder, owned by the
     ARScene Java object) — there is no NDK media pipeline here. This class's
     role is just to pull a YUV camera image + pose + intrinsics out of the
     ARCore frame each frame and hand them across the JNI boundary; see
     recordFrameForRecording() and setRecordingJavaCallback() below.
     */
    bool isRecordingSupported() const override { return true; }
    bool isRecordingDepthSupported() const override;
    void startRecording(const VROARRecordingConfig &config,
                         std::function<void()> onSuccess,
                         std::function<void(std::string error)> onFailure) override;
    /*
     The files are written in Java, so the result passed here carries only
     success; ARScene.stopRecording() returns the counts and sizes.
     */
    using VROARSession::stopRecording;
    void stopRecording(std::function<void(const VROARRecordingResult &result)> onStopped) override;
    VROARRecordingStatus getRecordingStatus() const override;

    /*
     Whether the recording started last writes depth: it asked for it and the
     session was measuring depth. Valid from the startRecording() success callback.
     */
    bool isRecordingDepth() const { return _recordingDepth; }
    VROARCaptureConditions getCaptureConditions() const override;

    /*
     Android-only, not part of VROARSession's shared interface: the JNI layer
     (ARSceneController_JNI.cpp) calls this with a global ref to the Java
     ARScene object before calling startRecording(), so recordFrameForRecording()
     has something to call back into. Pass nullptr to release the held ref
     (done automatically by stopRecording()).
     */
    void setRecordingJavaCallback(jobject javaARScene);

    /*
     Called by the JNI layer if Java's ARSessionRecorder hits an IOException
     mid-recording (e.g. MediaCodec/MediaMuxer failure) — flips getRecordingStatus()
     to IOError so the JS layer can surface it instead of silently losing frames.
     */
    void reportRecordingError(std::string error);

#pragma mark - [Internal] Configuration

    /*
     Invoked when ARCore is installed on the device: sets the ARCore session implementation.
     This object will own the session.
     */
    void setARCoreSession(arcore::Session *session, std::shared_ptr<VROFrameSynchronizer> synchronizer);

    arcore::Session *getSessionInternal() {
        return _session;
    }

#pragma mark - [Internal] Camera Background

    GLuint getCameraTextureId() const;

    /*
     Initialize the camera background texture and install it on the ARCore session.
     */
    void initCameraTexture(std::shared_ptr<VRODriverOpenGL> driver);

    /*
     Invalidate the camera texture after an EGL context loss. Resets the texture ID to 0
     and releases the backing VROTexture without calling any GL delete functions (the old
     context is already gone). initCameraTexture() will allocate fresh GL objects in the
     new context on the next renderFrame().
     */
    void invalidateCameraTexture();

    void setDisplayGeometry(VROARDisplayRotation rotation, int width, int height);
    VROARDisplayRotation getDisplayRotation() const {  return _displayRotation; }
    int getWidth() const { return _width; }
    int getHeight() const { return _height; }

    /*
     Retrieve the shared rotated camera image data array. The data must be of the
     given size in bytes.
     */
    uint8_t *getRotatedCameraImageData(int size);

#pragma mark - [Internal] Anchors

    std::shared_ptr<VROARAnchor> getAnchorWithId(std::string anchorId);
    std::shared_ptr<VROARAnchor> getAnchorForNative(arcore::Anchor *anchor);
    std::string getKeyForTrackable(arcore::Trackable *trackable);
    std::shared_ptr<VROARAnchorARCore> getAnchorForTrackable(arcore::Trackable *trackable);

private:

    /*
     Moves a ReactVision resolve result onto an ARCore anchor added to this session.
     Invoke from the rendering thread.
     */
    std::shared_ptr<VROARAnchor> trackResolvedAnchor(std::shared_ptr<VROARAnchor> resolved);

    /*
     AR session recording (see the public API above). Global ref to the Java
     ARScene object recordFrameForRecording() calls back into; released in
     stopRecording()/setRecordingJavaCallback(nullptr).
     */
    jobject _recordingJavaCallback = nullptr;
    VROARRecordingStatus _recordingStatus = VROARRecordingStatus::None;
    void recordFrameForRecording(VROARFrameARCore *arFrame);

    /*
     Whether the running recording writes depth (see isRecordingDepth()), and the timestamp of the last
     depth image handed to it (-1 before the first). Only touched on the render
     thread.
     */
    bool _recordingDepth = false;

    /*
     The torch is on for the running recording (VROARRecordingConfig::torch), and goes
     off when it stops. _torchEnabled is what the ARCore config asks for.
     */
    bool _recordingTorch = false;
    bool _torchEnabled = false;

    /*
     Capture conditions for the last frame (see VROARCaptureConditions), updated in
     updateFrame() and read from any thread. The raw values also go to the recorder.
     */
    void updateCaptureConditions(VROARFrameARCore *arFrame);
    VROARCaptureMonitor _captureMonitor;
    mutable std::mutex _captureMutex;
    double _frameExposureSeconds = -1;
    double _frameIso = -1;
    double _frameLight = -1;
    int _frameTrackingState = 0;   // 0 normal, 1 limited, 2 not available
    int _frameTrackingReason = 0;  // arcore::TrackingFailureReason
    int64_t _lastRecordedDepthTimestampNs = -1;

    /*
     Copies the frame's smoothed depth (16-bit, millimetres) and the raw depth's
     confidence (8-bit) into tightly packed buffers, unless the depth image is
     not newer than the last recorded one by the recording's minimum interval.
     Returns false, with the outputs unspecified, when there is nothing to record.
     */
    bool copyDepthForRecording(std::vector<uint8_t> &depth, std::vector<uint8_t> &confidence,
                               int *width, int *height, int64_t *timestampNs);

    /*
     The ARCore session.
     */
    arcore::Session *_session;

    /*
     Per frame handling.
     */
    std::shared_ptr<VROFrameSynchronizer> _synchronizer;

    /*
     Reusable ARCore frame object.
     */
    arcore::Frame *_frame;
    int _frameCount;

    /*
     The last computed ARFrame.
     */
    std::unique_ptr<VROARFrame> _currentFrame;
    
    /*
     The current viewport and camera orientation.
     */
    VROViewport _viewport;
    VROCameraOrientation _orientation;

#pragma mark - [Private] Configuration

    arcore::LightingMode _lightingMode;
    arcore::PlaneFindingMode _planeFindingMode;
    arcore::UpdateMode _updateMode;
    arcore::CloudAnchorMode _cloudAnchorMode;
    arcore::FocusMode _focusMode;
    arcore::DepthMode _depthMode;
    arcore::SemanticMode _semanticMode;
    arcore::GeospatialMode _geospatialMode;
    bool _semanticModeEnabled = false;
    bool _worldMeshDepthNeeded = false;  // set by onWorldMeshEnabled
    bool _frontCameraEnabled = false;            // use front camera via AR_AUGMENTED_FACE_MODE_MESH3D
    bool _paused = false;  // pause() was called and run() has not been since: a config change keeps it paused
    bool _cloudAnchorsDisabledForFaceMode = false; // once disabled for face mode, keep disabled

    // High by default, as the session is created: ViroCore apps can create the anchor provider at
    // the first host, too late to raise the resolution for it.
    VROCameraImageResolution _imageResolution = VROCameraImageResolution::High;
    bool _highResolutionImageNeeded = false;   // see requireHighResolutionImage()
    bool _recordingNeedsHighResolution = false;
    bool _highResolutionImageSelected = true;  // the camera config now in ARCore
    int _cameraConfigGeneration = 0;

    bool wantsHighResolutionImage() const;
    // False with the front camera, whose config has one size; going back selects the right one.
    bool needsCameraImageResolutionChange() const;
    bool canChangeCameraImageResolution() const;
    void applyCameraImageResolution();
    bool updateARCoreConfig();
    arcore::DepthMode computeNeededDepthMode() const;

#pragma mark - [Private] ARCore Image Tracking

    arcore::AugmentedImageDatabase *_currentARCoreImageDatabase;
    std::vector<std::shared_ptr<VROARImageTarget>> _imageTargets;

    /*
     This is a helper function that synchronously adds the target to the database. This function
     should not be called on the rendering thread (as per ARCore guidance).
     */
    void addTargetToDatabase(std::shared_ptr<VROARImageTarget> target,
                             arcore::AugmentedImageDatabase *database);

    /*
     This function rotates the given grayscaleImage so that the image is "Up" based on the given
     orientation. This function sets the given pointers to their new values (keep in mind that
     the caller should free the rotated grayscaleImage when they're done with it).
     */
    void rotateImageForOrientation(uint8_t **grayscaleImage, int *width, int *height, size_t *stride,
                                   VROImageOrientation orientation);

#pragma mark - [Private] Anchor Processing

    /*
     Vector of all anchors that have been added to this session.
     */
    std::vector<std::shared_ptr<VROARAnchorARCore>> _anchors;

    /*
     Map of ARCore anchors ("native" anchors) to their Viro representation.
     Required so we can update VROARAnchors when their ARCore counterparts are
     updated.
     */
    std::map<std::string, std::shared_ptr<VROARAnchorARCore>> _nativeAnchorMap;

    /*
     Hosts and resolves cloud anchors via ARCore.
     */
    std::shared_ptr<VROCloudAnchorProviderARCore> _cloudAnchorProvider;

    /*
     Hosts and resolves cloud anchors via ReactVision backend.
     Active when setCloudAnchorProvider(ReactVision) is called.
     */
    std::shared_ptr<VROCloudAnchorProviderReactVision> _cloudAnchorProviderRV;
    std::string _rvApiKey;
    std::string _rvProjectId;
    std::string _rvEndpoint;

    /*
     Manages geospatial anchors via ReactVision backend.
     Active when setGeospatialAnchorProvider(ReactVision) is called.
     */
    std::shared_ptr<ReactVisionCCA::RVCCAGeospatialProvider> _geospatialProviderRV;

    /*
     Last GPS location pushed from Java LocationManager (ReactVision provider path).
     Updated via setLastKnownLocation(); read via getCameraGeospatialPose().
     */
    mutable VROGeospatialPose _lastKnownGPSPose;

    /*
     Bumped every setLastKnownLocation() call; see getGpsFixSeq().
     recordFrameForRecording() tracks the last value it already attached in
     _lastRecordingGpsFixSeq.
     */
    int _gpsFixSeq = 0;
    // Guards _lastKnownGPSPose, _gpsFixSeq and _lastRecordingGpsFixSeq between
    // the JNI location callback (main thread) and the recorder (render thread).
    mutable std::mutex _gpsPoseMutex;
    int _lastRecordingGpsFixSeq = 0;
    // See setCameraHeading(); guarded by _gpsPoseMutex.
    double _cameraHeading = 0.0;
    double _cameraHeadingAccuracy = -1.0;

    /*
     Per-frame anchor and trackable update handling.
     */
    void processUpdatedAnchors(VROARFrameARCore *frame);

    /*
     These methods sync Viro anchors (representing ARCore *trackables*) with their corresponding
     ARCore objects. The ARCore objects contain all the updated information.
     */
    void syncPlaneWithARCore(std::shared_ptr<VROARPlaneAnchor> plane, arcore::Plane *planeAR);
    void syncImageAnchorWithARCore(std::shared_ptr<VROARImageAnchor> imageAnchor,
                                   arcore::AugmentedImage *imageAR);

#pragma mark - [Private] Camera Background

    /*
     Background to be assigned to the VROScene.
     */
    std::shared_ptr<VROTexture> _background;

    /*
     The GL_TEXTURE_EXTERNAL_OES texture used for the camera background.
     */
    GLuint _cameraTextureId;

    /*
     The display rotation used by ARCore.
     */
    VROARDisplayRotation _displayRotation;

    /*
     The width and height used by the viewport (and corresponding camera texture).
     */
    int _width;
    int _height;

    /*
     Stores the RGBA8 rotated camera image data, each frame. This is kept here instead of in
     VROARCameraARCore so that it can be re-used each frame. VROARCameraARCore never exposes this
     to external clients, it only exposes the 'cropped' image data, which matches what's visible
     by the AR viewport.
     */
    int _rotatedImageDataLength;
    uint8_t *_rotatedImageData;

    /*
     Driver used for creating textures.
     */
    std::weak_ptr<VRODriverOpenGL> _driver;

    /*
     Depth texture management.
     */
    std::shared_ptr<VROTexture> _depthTexture;
    std::vector<float> _depthFloatBuffer; // Reusable buffer for depth conversion
    void updateDepthTexture();

    /*
     Semantic label texture (R8, per-pixel label 0-11).
     Pixels with confidence below _semanticConfidenceThreshold are set to label 0 (unlabeled)
     before upload, reducing noise at segmentation boundaries.
     Temporal holdout is applied so pixels don't flicker to unlabeled for isolated frames.
     */
    std::shared_ptr<VROTexture> _semanticTexture;
    float _semanticConfidenceThreshold = 0.0f;

    /*
     Confidence texture (R8, 0=uncertain, 255=certain) paired with _semanticTexture.
     Always non-null once the first semantic frame arrives (initialised to 1×1 white).
     */
    std::shared_ptr<VROTexture> _semanticConfidenceTexture;

    /*
     Per-pixel holdout buffers for temporal anti-flicker.
     When a pixel transitions label→unlabeled for a single frame, the previous label
     and a decayed confidence value are held, suppressing boundary flicker.
     */
    std::vector<uint8_t> _prevSemanticData;
    std::vector<uint8_t> _prevConfidenceData;

    void updateSemanticTexture();

public:
    std::shared_ptr<VROTexture> getDepthTexture() { return _depthTexture; }
    std::shared_ptr<VROTexture> getSemanticTexture() { return _semanticTexture; }
    std::shared_ptr<VROTexture> getSemanticConfidenceTexture() override { return _semanticConfidenceTexture; }
    void setSemanticConfidenceThreshold(float threshold) { _semanticConfidenceThreshold = threshold; }

};

#endif /* VROARSessionARCore_h */
