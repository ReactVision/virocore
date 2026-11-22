//
//  VROARSessionRecorderIOS.mm
//  ViroKit
//
//  See VROARSessionRecorderIOS.h.
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

#include <cmath>
#include "VROARSessionRecorderIOS.h"
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 110000

#include "VROLog.h"
#include "VROMatrix4f.h"
#include "VROQuaternion.h"
#include "VROConvert.h"
#include "VROCameraTexture.h" // VROCameraOrientation

#include <algorithm>

#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreImage/CoreImage.h>
#include <cstring>
#include <memory>

// Matches ARFrame.capturedImage's documented format. If a future OS/device
// combination hands us something else, recordFrame() logs once and skips
// video for that session rather than crash on a format AVAssetWriter can't
// take as configured.
static const OSType kExpectedPixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;

// CoreMotion reports acceleration in G, Android in m/s^2, and session.jsonl has one
// schema for both. m/s^2 wins (it matches the gyro and the SLAM convention).
static const double kGravityMetresPerSecondSquared = 9.80665;

// Depth is sampled at most this often (10 Hz), by ARFrame.timestamp.
static const double kDepthMinIntervalSeconds = 0.1;

// Depth frames waiting to be written before new ones are dropped.
static const int kMaxPendingDepthFrames = 12;

// Video bitrate when VROARRecordingConfig::bitrate is 0.
static const int kDefaultVideoBitrate = 11000000;

// High-resolution stills waiting to be encoded before new ones are dropped (each
// holds a 12 MP pixel buffer).
static const int kMaxPendingStills = 3;

static bool hevcEncoderAvailable() {
    return [[AVOutputSettingsAssistant availableOutputSettingsPresets]
               containsObject:AVOutputSettingsPresetHEVC1920x1080];
}

// ARKit's tracking state and reason as session.jsonl spells them.
static std::string trackingFields(ARCamera *camera) {
    const char *state = "normal";
    const char *reason = nullptr;
    switch (camera.trackingState) {
        case ARTrackingStateNotAvailable: state = "not_available"; break;
        case ARTrackingStateLimited: state = "limited"; break;
        case ARTrackingStateNormal: state = "normal"; break;
    }
    if (camera.trackingState == ARTrackingStateLimited) {
        switch (camera.trackingStateReason) {
            case ARTrackingStateReasonInitializing: reason = "initializing"; break;
            case ARTrackingStateReasonExcessiveMotion: reason = "excessive_motion"; break;
            case ARTrackingStateReasonInsufficientFeatures: reason = "insufficient_features"; break;
            case ARTrackingStateReasonRelocalizing: reason = "relocalizing"; break;
            default: break;
        }
    }
    std::string out = std::string(",\"tracking\":\"") + state + "\",\"tracking_reason\":";
    out += reason ? std::string("\"") + reason + "\"" : std::string("null");
    return out;
}

// Writes tightly packed grayscale pixels as a PNG. bitsPerComponent is 8 or 16;
// 16-bit samples are host-endian (little) and ImageIO stores them big-endian.
static bool writeGrayscalePNG(NSString *path, const void *pixels, size_t width, size_t height,
                              size_t bitsPerComponent) {
    size_t bytesPerRow = width * (bitsPerComponent / 8);
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, pixels, bytesPerRow * height, NULL);
    CGBitmapInfo bitmapInfo = kCGImageAlphaNone |
        (bitsPerComponent == 16 ? kCGBitmapByteOrder16Little : kCGBitmapByteOrderDefault);
    CGImageRef image = CGImageCreate(width, height, bitsPerComponent, bitsPerComponent, bytesPerRow,
                                     gray, bitmapInfo, provider, NULL, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(gray);
    if (!image) {
        return false;
    }

    bool written = false;
    CGImageDestinationRef destination = CGImageDestinationCreateWithURL(
        (__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, NULL);
    if (destination) {
        CGImageDestinationAddImage(destination, image, NULL);
        written = CGImageDestinationFinalize(destination);
        CFRelease(destination);
    }
    CGImageRelease(image);
    return written;
}

VROARSessionRecorderIOS::VROARSessionRecorderIOS() :
    _status(VROARRecordingStatus::None),
    _running(false),
    _stopping(false),
    _startTimestamp(0),
    _videoWriter(nil),
    _videoWriterInput(nil),
    _videoAdaptor(nil),
    _loggedPixelFormatMismatch(false),
    _videoDisabled(false),
    _videoWidth(0),
    _videoHeight(0),
    _lastFrameTimestamp(0),
    _poseCount(0),
    _gpsFixCount(0),
    _lastPoseTimestamp(0),
    _depthRequested(false),
    _lastDepthTimestamp(0),
    _depthCount(0),
    _depthQueue(nil),
    _depthPending(0),
    _depthWritten(0),
    _depthBytes(0),
    _maxExposureSeconds(0),
    _torch(false),
    _hevc(false),
    _bitrate(kDefaultVideoBitrate),
    _stillsRequested(false),
    _stillQueue(nil),
    _stillPending(0),
    _stillCount(0),
    _stillWritten(0),
    _motionManager(nil),
    _imuQueue(nil),
    _wroteHeader(false) {
}

VROARSessionRecorderIOS::~VROARSessionRecorderIOS() {
    stop();
}

bool VROARSessionRecorderIOS::start(const VROARRecordingConfig &config,
                                     std::function<void()> onSuccess,
                                     std::function<void(std::string error)> onFailure) {
    if (_status == VROARRecordingStatus::Recording) {
        if (onFailure) onFailure("Already recording");
        return false;
    }
    if (_stopping) {
        if (onFailure) onFailure("The previous recording is still being saved");
        return false;
    }

    NSString *dir = [NSString stringWithUTF8String:config.outputDir.c_str()];
    NSError *dirError = nil;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:dir
                                    withIntermediateDirectories:YES
                                                     attributes:nil
                                                          error:&dirError]) {
        if (onFailure) onFailure(std::string("Could not create output directory: ") +
                                  [dirError.localizedDescription UTF8String]);
        return false;
    }

    _outputDir = config.outputDir;
    _startTimestamp = 0;
    _wroteHeader = false;
    _loggedPixelFormatMismatch = false;
    _videoDisabled = false;
    _videoWidth = 0;
    _videoHeight = 0;
    _lastFrameTimestamp = 0;
    _lastPoseTimestamp = 0;
    _poseCount = 0;
    _gpsFixCount = 0;
    _lastDepthTimestamp = 0;
    _depthCount = 0;
    _depthPending = 0;
    _depthWritten = 0;
    _depthBytes = 0;

    _maxExposureSeconds = config.maxExposureSeconds > 0 ? config.maxExposureSeconds : 0;
    _torch = config.torch;
    _bitrate = config.bitrate > 0 ? config.bitrate : kDefaultVideoBitrate;
    _hevc = config.hevc && hevcEncoderAvailable();
    if (config.hevc && !_hevc) {
        pinfo("VROARSessionRecorderIOS: no HEVC encoder on this device, recording H.264");
    }

    _stillsRequested = false;
    _stillPending = 0;
    _stillCount = 0;
    _stillWritten = 0;
    if (config.stills) {
        if (@available(iOS 16.0, *)) {
            NSError *stillDirError = nil;
            NSString *stillDir = [dir stringByAppendingPathComponent:@"stills"];
            if (![[NSFileManager defaultManager] createDirectoryAtPath:stillDir
                                            withIntermediateDirectories:YES
                                                             attributes:nil
                                                                  error:&stillDirError]) {
                perr("VROARSessionRecorderIOS: could not create stills directory (%s), recording without stills",
                     [stillDirError.localizedDescription UTF8String]);
            } else {
                _stillsRequested = true;
                if (!_stillQueue) {
                    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
                        DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
                    _stillQueue = dispatch_queue_create("com.viro.ar.recorder.stills", attr);
                }
            }
        } else {
            pinfo("VROARSessionRecorderIOS: stills need iOS 16, recording without them");
        }
    }

    _depthRequested = config.depth;
    if (_depthRequested) {
        NSError *depthDirError = nil;
        NSString *depthDir = [dir stringByAppendingPathComponent:@"depth"];
        if (![[NSFileManager defaultManager] createDirectoryAtPath:depthDir
                                        withIntermediateDirectories:YES
                                                         attributes:nil
                                                              error:&depthDirError]) {
            perr("VROARSessionRecorderIOS: could not create depth directory (%s), recording without depth",
                 [depthDirError.localizedDescription UTF8String]);
            _depthRequested = false;
        } else if (!_depthQueue) {
            dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
            _depthQueue = dispatch_queue_create("com.viro.ar.recorder.depth", attr);
        }
    }

    // video.mp4 itself is created lazily, on the first recordFrame(), once we
    // know the camera's actual image resolution (AVAssetWriterInput's output
    // settings are fixed at creation time).
    _videoWriter = nil;
    _videoWriterInput = nil;
    _videoAdaptor = nil;

    std::string sidecarPath = _outputDir + "/session.jsonl";
    _sidecar.open(sidecarPath, std::ios::out | std::ios::trunc);
    if (!_sidecar.is_open()) {
        if (onFailure) onFailure("Could not open session.jsonl for writing at " + sidecarPath);
        return false;
    }

    // Raw IMU: CMMotionManager's un-fused accelerometer/gyro APIs (NOT
    // startDeviceMotionUpdates, which is sensor fusion). Deliberately a tap
    // independent of ARKit — see plan §2.1.
    _motionManager = [[CMMotionManager alloc] init];
    if (!_motionManager.isAccelerometerAvailable || !_motionManager.isGyroAvailable) {
        closeSidecar();
        if (onFailure) onFailure("Raw accelerometer/gyro not available on this device");
        return false;
    }
    _imuQueue = [[NSOperationQueue alloc] init];
    _imuQueue.maxConcurrentOperationCount = 1;
    _imuQueue.name = @"com.viro.ar.recorder.imu";

    _motionManager.accelerometerUpdateInterval = 1.0 / 100.0;
    _motionManager.gyroUpdateInterval = 1.0 / 100.0;

    __block CMAcceleration lastAccel = {0, 0, 0};
    __block BOOL haveAccel = NO;
    __block CMRotationRate lastGyro = {0, 0, 0};
    __block BOOL haveGyro = NO;

    // CoreMotion delivers accel/gyro as two independent streams with their
    // own timestamps — there is no synced "raw IMU sample" API on iOS. We
    // pair them by writing one `imu` line per accelerometer sample, using
    // whatever gyro sample most recently arrived (a standard "zip-latest"
    // pairing; the two streams run at the same configured rate so the skew
    // is at most one sample period).
    [_motionManager startGyroUpdatesToQueue:_imuQueue withHandler:^(CMGyroData *data, NSError *error) {
        if (data) {
            lastGyro = data.rotationRate;
            haveGyro = YES;
        }
    }];
    [_motionManager startAccelerometerUpdatesToQueue:_imuQueue withHandler:^(CMAccelerometerData *data, NSError *error) {
        if (!data) return;
        lastAccel = data.acceleration;
        haveAccel = YES;
        if (!haveGyro) return; // wait for at least one gyro sample so the line isn't half-zero
        this->writeImuLine(data.timestamp, lastAccel.x, lastAccel.y, lastAccel.z,
                            lastGyro.x, lastGyro.y, lastGyro.z);
    }];

    // Gravity for the `pose` line's ground-truth reference — this is exactly
    // what CMDeviceMotion's fusion already separates out; running it
    // alongside the raw taps above is independent and does not affect them.
    if (_motionManager.isDeviceMotionAvailable) {
        [_motionManager startDeviceMotionUpdatesUsingReferenceFrame:CMAttitudeReferenceFrameXArbitraryZVertical];
    }

    _status = VROARRecordingStatus::Recording;
    _running = true;
    if (onSuccess) onSuccess();
    return true;
}

VROARRecordingResult VROARSessionRecorderIOS::stop() {
    VROARRecordingResult result;
    AVAssetWriter *writerToFinish = nil;
    AVAssetWriterInput *inputToFinish = nil;
    bool failedWhileRecording = false;
    {
        // Flip _status away from Recording under the same lock recordFrame()
        // takes around its own status check + appendPixelBuffer call — see
        // the _stateMutex comment in the header. Anything recordFrame() does
        // after this block either completed before we got the lock (fine,
        // that frame is already in the file) or observes the new status and
        // returns early, so markAsFinished below can never race a concurrent
        // append.
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (!_running) {
            result.error = "Not recording";
            return result;
        }
        _running = false;
        _stopping = true;
        failedWhileRecording = _status == VROARRecordingStatus::IOError;
        _status = VROARRecordingStatus::None;
        writerToFinish = _videoWriter;
        inputToFinish = _videoWriterInput;
        _videoWriter = nil;
        _videoWriterInput = nil;
        _videoAdaptor = nil;
    }

    // Depth frames still queued write their sidecar lines, so they must land
    // before the sidecar is flushed and closed.
    if (_depthQueue) {
        dispatch_sync(_depthQueue, ^{});
    }
    // Stills likewise: their `still` lines go into the buffered sidecar.
    if (_stillQueue) {
        dispatch_sync(_stillQueue, ^{});
    }

    if (_motionManager) {
        [_motionManager stopAccelerometerUpdates];
        [_motionManager stopGyroUpdates];
        [_motionManager stopDeviceMotionUpdates];
        _motionManager = nil;
    }
    _imuQueue = nil;

    bool finishFailed = false;
    if (writerToFinish && writerToFinish.status == AVAssetWriterStatusWriting) {
        [inputToFinish markAsFinished];
        dispatch_semaphore_t sema = dispatch_semaphore_create(0);
        __block BOOL completed = NO;
        [writerToFinish finishWritingWithCompletionHandler:^{
            completed = YES;
            dispatch_semaphore_signal(sema);
        }];
        // Bounded wait so a stuck encoder can't hang the caller forever (e.g.
        // app backgrounding) — raised from 5s since draining a 4K/H.264
        // session's last buffered frames can legitimately take longer than
        // that. If this still elapses, the recording is genuinely incomplete
        // (no moov atom will ever be written for it) — surfaced as IOError
        // below instead of silently reporting success on an unplayable file.
        dispatch_semaphore_wait(sema, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(20.0 * NSEC_PER_SEC)));
        if (!completed || writerToFinish.status != AVAssetWriterStatusCompleted) {
            perr("VROARSessionRecorderIOS: finishWriting did not complete (status=%ld, error=%s) — "
                 "video.mp4 is likely missing its moov atom and will not decode",
                 (long)writerToFinish.status,
                 writerToFinish.error ? [writerToFinish.error.localizedDescription UTF8String] : "none");
            std::lock_guard<std::mutex> lock(_stateMutex);
            _status = VROARRecordingStatus::IOError;
            finishFailed = true;
        }
    }

    closeSidecar();

    {
        std::lock_guard<std::mutex> lock(_sidecarMutex);
        result.frames = _poseCount;
        result.gpsFixes = _gpsFixCount;
        result.durationSec = _poseCount > 0 ? _lastPoseTimestamp - _startTimestamp : 0;
    }
    result.depthFrames = _depthWritten.load();
    result.stills = _stillWritten.load();

    NSFileManager *fileManager = [NSFileManager defaultManager];
    NSString *dir = [NSString stringWithUTF8String:_outputDir.c_str()];
    int64_t bytes = _depthBytes.load();
    for (NSString *name in @[ @"video.mp4", @"session.jsonl" ]) {
        NSDictionary *attributes = [fileManager attributesOfItemAtPath:[dir stringByAppendingPathComponent:name]
                                                                 error:nil];
        bytes += (int64_t)[attributes fileSize];
    }
    result.bytes = bytes;

    if (finishFailed) {
        result.error = "video.mp4 could not be finalized";
    } else if (failedWhileRecording) {
        result.error = "Recording stopped after a write error";
    } else if (_videoDisabled || _loggedPixelFormatMismatch) {
        result.error = "Video could not be written, video.mp4 is incomplete";
    } else if (result.frames == 0) {
        result.error = "No frames were recorded";
    }
    result.success = result.error.empty();
    _stopping = false;
    return result;
}

VROARRecordingStatus VROARSessionRecorderIOS::getStatus() const {
    return _status;
}

void VROARSessionRecorderIOS::closeSidecar() {
    flushBufferedLinesSorted();
    std::lock_guard<std::mutex> lock(_sidecarMutex);
    if (_sidecar.is_open()) {
        _sidecar.close();
    }
}

void VROARSessionRecorderIOS::writeHeaderIfNeeded(ARFrame *frame) {
    if (_wroteHeader) return;
    _wroteHeader = true;

    matrix_float3x3 intrinsics = frame.camera.intrinsics;
    CGSize res = frame.camera.imageResolution;

    char maxExposure[32];
    if (_maxExposureSeconds > 0) {
        snprintf(maxExposure, sizeof(maxExposure), "%.6f", _maxExposureSeconds);
    } else {
        snprintf(maxExposure, sizeof(maxExposure), "null");
    }

    char buf[896];
    // Extrinsics default to identity — a safe fallback; iOS
    // does not expose a per-device IMU/camera calibration to do better here.
    snprintf(buf, sizeof(buf),
        "{\"type\":\"header\",\"intrinsics\":{\"fx\":%.4f,\"fy\":%.4f,\"cx\":%.4f,\"cy\":%.4f,\"width\":%d,\"height\":%d},"
        "\"extrinsics\":{\"q_imu_cam\":[0,0,0,1],\"p_imu_cam\":[0,0,0],\"time_offset\":0.0},\"depth\":%s,"
        "\"capture\":{\"codec\":\"%s\",\"bitrate\":%d,\"max_exposure\":%s,\"torch\":%s,\"stills\":%s}}",
        intrinsics.columns[0][0], intrinsics.columns[1][1],
        intrinsics.columns[2][0], intrinsics.columns[2][1],
        (int)res.width, (int)res.height, _depthRequested ? "true" : "false",
        _hevc ? "hevc" : "h264", _bitrate, maxExposure, _torch ? "true" : "false",
        _stillsRequested ? "true" : "false");

    std::lock_guard<std::mutex> lock(_sidecarMutex);
    _sidecar << buf << "\n";
    _sidecar.flush();
}

void VROARSessionRecorderIOS::writeImuLine(double tSec, double ax, double ay, double az,
                                            double gx, double gy, double gz) {
    if (_status != VROARRecordingStatus::Recording) return;
    // CMAccelerometerData/.timestamp is seconds since device boot (matches
    // ARFrame.timestamp's clock), converted to the sidecar's nanoseconds.
    int64_t tNs = (int64_t)(tSec * 1e9);
    char buf[256];
    snprintf(buf, sizeof(buf),
        "{\"type\":\"imu\",\"t\":%lld,\"accel\":[%.6f,%.6f,%.6f],\"gyro\":[%.6f,%.6f,%.6f]}",
        (long long)tNs,
        ax * kGravityMetresPerSecondSquared,
        ay * kGravityMetresPerSecondSquared,
        az * kGravityMetresPerSecondSquared,
        gx, gy, gz);

    // Buffered, not written immediately — see the _bufferedLines comment in
    // the header. Sorted by `t` and flushed at stop().
    std::lock_guard<std::mutex> lock(_sidecarMutex);
    if (_sidecar.is_open()) {
        _bufferedLines.push_back({tNs, std::string(buf)});
    }
}

void VROARSessionRecorderIOS::setLocationReading(const VROARRecordingGeoReading &reading) {
    std::lock_guard<std::mutex> lock(_geoMutex);
    _pendingGeo = reading;
}

void VROARSessionRecorderIOS::writePoseLine(ARFrame *frame, double iso) {
    VROMatrix4f transform = VROConvert::toMatrix4f(frame.camera.transform);
    VROMatrix4f rotationOnly = transform;
    rotationOnly[12] = 0; rotationOnly[13] = 0; rotationOnly[14] = 0;
    VROQuaternion q(rotationOnly);
    const float *m = transform.getArray();

    CMAcceleration gravity = {0, 0, 0};
    if (_motionManager && _motionManager.deviceMotion) {
        gravity = _motionManager.deviceMotion.gravity;
    }

    // Take and clear whatever setLocationReading() last
    // delivered — a pose only ever carries a reading taken at (as close as
    // the caller can manage) this instant, not a stale one repeated on every
    // subsequent frame. See the header's VROARRecordingGeoReading doc.
    VROARRecordingGeoReading geo;
    {
        std::lock_guard<std::mutex> lock(_geoMutex);
        geo = _pendingGeo;
        _pendingGeo = VROARRecordingGeoReading();
    }

    int64_t tNs = (int64_t)(frame.timestamp * 1e9);
    char buf[384];
    snprintf(buf, sizeof(buf),
        "{\"type\":\"pose\",\"t\":%lld,\"orientation\":[%.6f,%.6f,%.6f,%.6f],"
        "\"position\":[%.6f,%.6f,%.6f],\"gravity\":[%.6f,%.6f,%.6f]}",
        (long long)tNs, q.X, q.Y, q.Z, q.W, m[12], m[13], m[14],
        gravity.x * kGravityMetresPerSecondSquared,
        gravity.y * kGravityMetresPerSecondSquared,
        gravity.z * kGravityMetresPerSecondSquared);
    std::string line(buf);

    // What ViroScan needs to judge low light and motion blur: the sensor's exposure
    // (and ISO, when the session could read it), ARKit's light estimate and the
    // tracking state. Each field is left out when the platform gives nothing.
    std::string conditions;
    if (@available(iOS 13.0, *)) {
        NSTimeInterval exposure = frame.camera.exposureDuration;
        if (exposure > 0) {
            char isoField[32];
            if (iso > 0) {
                snprintf(isoField, sizeof(isoField), "%.1f", iso);
            } else {
                snprintf(isoField, sizeof(isoField), "null");
            }
            char expBuf[128];
            snprintf(expBuf, sizeof(expBuf), ",\"exposure\":{\"duration\":%.6f,\"iso\":%s,\"offset\":%.3f}",
                     exposure, isoField, frame.camera.exposureOffset);
            conditions += expBuf;
        }
    }
    if (frame.lightEstimate) {
        char lightBuf[96];
        snprintf(lightBuf, sizeof(lightBuf), ",\"light\":{\"intensity\":%.1f,\"unit\":\"lumen\"}",
                 frame.lightEstimate.ambientIntensity);
        conditions += lightBuf;
    }
    conditions += trackingFields(frame.camera);
    line.insert(line.size() - 1, conditions); // before the closing '}'

    // A position without a valid heading is still written, with the heading
    // fields null: the reader judges position and heading separately.
    bool hasGps = false;
    if (geo.hasGps && std::isfinite(geo.latitude) && std::isfinite(geo.longitude) &&
        std::isfinite(geo.altitude)) {
        char gpsBuf[256];
        char hAccField[48];
        char headingField[48];
        char headingAccField[48];
        bool headingOk = geo.hasHeading && std::isfinite(geo.headingDegrees) &&
                         geo.headingDegrees >= 0 && geo.headingDegrees < 360;
        if (geo.hAccuracy >= 0) {
            snprintf(hAccField, sizeof(hAccField), "%.3f", geo.hAccuracy);
        } else {
            snprintf(hAccField, sizeof(hAccField), "null");
        }
        if (headingOk) {
            snprintf(headingField, sizeof(headingField), "%.3f", geo.headingDegrees);
        } else {
            snprintf(headingField, sizeof(headingField), "null");
        }
        if (headingOk && geo.headingAccuracyDegrees >= 0) {
            snprintf(headingAccField, sizeof(headingAccField), "%.3f", geo.headingAccuracyDegrees);
        } else {
            snprintf(headingAccField, sizeof(headingAccField), "null");
        }
        snprintf(gpsBuf, sizeof(gpsBuf),
            ",\"gps\":{\"lat\":%.8f,\"lon\":%.8f,\"alt\":%.3f,"
            "\"h_accuracy\":%s,\"heading\":%s,\"heading_accuracy\":%s}",
            geo.latitude, geo.longitude, geo.altitude,
            hAccField, headingField, headingAccField);
        line.insert(line.size() - 1, gpsBuf); // before the closing '}'
        hasGps = true;
    }

    // Buffered, not written immediately — see the _bufferedLines comment in
    // the header. Sorted by `t` and flushed at stop().
    std::lock_guard<std::mutex> lock(_sidecarMutex);
    if (_sidecar.is_open()) {
        _bufferedLines.push_back({tNs, line});
        _poseCount++;
        if (hasGps) _gpsFixCount++;
        _lastPoseTimestamp = frame.timestamp;
    }
}

void VROARSessionRecorderIOS::recordDepth(ARFrame *frame) {
    if (@available(iOS 14.0, *)) {
        ARDepthData *depthData = frame.sceneDepth;
        if (!depthData || !depthData.depthMap || !depthData.confidenceMap) {
            return;
        }
        if (_lastDepthTimestamp != 0 && frame.timestamp - _lastDepthTimestamp < kDepthMinIntervalSeconds) {
            return;
        }
        if (_depthPending.load() >= kMaxPendingDepthFrames) {
            return;
        }

        CVPixelBufferRef depthMap = depthData.depthMap;
        CVPixelBufferRef confidenceMap = depthData.confidenceMap;
        if (CVPixelBufferGetPixelFormatType(depthMap) != kCVPixelFormatType_DepthFloat32 ||
            CVPixelBufferGetPixelFormatType(confidenceMap) != kCVPixelFormatType_OneComponent8) {
            return;
        }
        size_t width = CVPixelBufferGetWidth(depthMap);
        size_t height = CVPixelBufferGetHeight(depthMap);
        if (width == 0 || height == 0 ||
            CVPixelBufferGetWidth(confidenceMap) != width || CVPixelBufferGetHeight(confidenceMap) != height) {
            return;
        }

        // ARKit recycles these buffers, so take tightly packed copies here (a few
        // hundred KB) and leave the conversion and encoding to the queue.
        auto depthCopy = std::make_shared<std::vector<float>>(width * height);
        auto confidenceCopy = std::make_shared<std::vector<uint8_t>>(width * height);

        CVPixelBufferLockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);
        const uint8_t *depthBase = (const uint8_t *)CVPixelBufferGetBaseAddress(depthMap);
        size_t depthStride = CVPixelBufferGetBytesPerRow(depthMap);
        for (size_t y = 0; y < height; y++) {
            memcpy(depthCopy->data() + y * width, depthBase + y * depthStride, width * sizeof(float));
        }
        CVPixelBufferUnlockBaseAddress(depthMap, kCVPixelBufferLock_ReadOnly);

        CVPixelBufferLockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);
        const uint8_t *confidenceBase = (const uint8_t *)CVPixelBufferGetBaseAddress(confidenceMap);
        size_t confidenceStride = CVPixelBufferGetBytesPerRow(confidenceMap);
        for (size_t y = 0; y < height; y++) {
            memcpy(confidenceCopy->data() + y * width, confidenceBase + y * confidenceStride, width);
        }
        CVPixelBufferUnlockBaseAddress(confidenceMap, kCVPixelBufferLock_ReadOnly);

        // The camera's intrinsics are for the captured image; the depth map has its
        // own size, and not necessarily the same aspect, so scale each axis.
        matrix_float3x3 intrinsics = frame.camera.intrinsics;
        CGSize res = frame.camera.imageResolution;
        double sx = (double)width / res.width;
        double sy = (double)height / res.height;
        double fx = intrinsics.columns[0][0] * sx;
        double fy = intrinsics.columns[1][1] * sy;
        double cx = intrinsics.columns[2][0] * sx;
        double cy = intrinsics.columns[2][1] * sy;

        double timestamp = frame.timestamp;
        int index = _depthCount++;
        _lastDepthTimestamp = frame.timestamp;
        _depthPending++;

        NSString *dir = [NSString stringWithUTF8String:_outputDir.c_str()];
        NSString *name = [NSString stringWithFormat:@"%06d", index];
        NSString *depthRel = [NSString stringWithFormat:@"depth/%@.png", name];
        NSString *confidenceRel = [NSString stringWithFormat:@"depth/%@_c.png", name];
        NSString *depthPath = [dir stringByAppendingPathComponent:depthRel];
        NSString *confidencePath = [dir stringByAppendingPathComponent:confidenceRel];

        dispatch_async(_depthQueue, ^{
            // Metres to millimetres; no measurement (NaN, zero, negative) stays 0.
            std::vector<uint16_t> millimetres(width * height);
            for (size_t i = 0; i < millimetres.size(); i++) {
                float metres = (*depthCopy)[i];
                if (!(metres > 0.0f)) {
                    millimetres[i] = 0;
                } else {
                    float mm = metres * 1000.0f + 0.5f;
                    millimetres[i] = mm >= 65535.0f ? 65535 : (uint16_t)mm;
                }
            }
            // ARConfidenceLevel is 0 (low), 1 (medium), 2 (high): stretched over 0-255
            for (uint8_t &c : *confidenceCopy) {
                c = c >= 2 ? 255 : (uint8_t)(c * 127);
            }

            bool written = writeGrayscalePNG(depthPath, millimetres.data(), width, height, 16) &&
                           writeGrayscalePNG(confidencePath, confidenceCopy->data(), width, height, 8);
            if (written) {
                int64_t tNs = (int64_t)(timestamp * 1e9);
                char buf[512];
                snprintf(buf, sizeof(buf),
                    "{\"type\":\"depth\",\"t\":%lld,\"file\":\"%s\",\"confidence\":\"%s\","
                    "\"width\":%d,\"height\":%d,\"scale\":1000,"
                    "\"fx\":%.4f,\"fy\":%.4f,\"cx\":%.4f,\"cy\":%.4f,\"source\":\"lidar\"}",
                    (long long)tNs, [depthRel UTF8String], [confidenceRel UTF8String],
                    (int)width, (int)height, fx, fy, cx, cy);
                NSFileManager *fileManager = [NSFileManager defaultManager];
                int64_t pngBytes = (int64_t)[[fileManager attributesOfItemAtPath:depthPath error:nil] fileSize] +
                                   (int64_t)[[fileManager attributesOfItemAtPath:confidencePath error:nil] fileSize];
                std::lock_guard<std::mutex> lock(_sidecarMutex);
                if (_sidecar.is_open()) {
                    _bufferedLines.push_back({tNs, std::string(buf)});
                    _depthWritten++;
                    _depthBytes += pngBytes;
                }
            } else {
                perr("VROARSessionRecorderIOS: could not write depth frame %s, skipping it", [name UTF8String]);
            }
            _depthPending--;
        });
    }
}

void VROARSessionRecorderIOS::flushBufferedLinesSorted() {
    std::lock_guard<std::mutex> lock(_sidecarMutex);
    if (!_sidecar.is_open()) {
        return;
    }
    // Stable sort: imu/pose lines carrying the same timestamp (rare, but
    // possible at 1ns granularity) keep their original relative order rather
    // than being shuffled arbitrarily.
    std::stable_sort(_bufferedLines.begin(), _bufferedLines.end(),
                      [](const SidecarLine &a, const SidecarLine &b) { return a.t < b.t; });
    for (const auto &line : _bufferedLines) {
        _sidecar << line.text << "\n";
    }
    _bufferedLines.clear();
}

void VROARSessionRecorderIOS::recordFrame(ARFrame *frame, double iso) {
    // Held for the whole call (including appendPixelBuffer below) so this can
    // never interleave with stop()'s status-flip + markAsFinished — see the
    // _stateMutex comment in the header.
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_status != VROARRecordingStatus::Recording || !frame) {
        return;
    }
    // ARKit can hand us the same frame twice. The muxer drops the repeat but the
    // sidecar would keep its pose, sliding every later pose onto the wrong frame.
    if (_lastFrameTimestamp != 0 && frame.timestamp <= _lastFrameTimestamp) {
        return;
    }
    _lastFrameTimestamp = frame.timestamp;

    if (_startTimestamp == 0) {
        _startTimestamp = frame.timestamp;
    }

    if (_depthRequested) {
        recordDepth(frame);
    }

    CVPixelBufferRef pixelBuffer = frame.capturedImage;
    bool appended = false;
    if (pixelBuffer) {
        if (CVPixelBufferGetPixelFormatType(pixelBuffer) != kExpectedPixelFormat) {
            if (!_loggedPixelFormatMismatch) {
                perr("VROARSessionRecorderIOS: capturedImage format changed unexpectedly, "
                     "skipping video for this session (session.jsonl still recorded)");
                _loggedPixelFormatMismatch = true;
            }
        } else {
            // Lazily create the writer once we know the real frame size —
            // AVAssetWriterInput's outputSettings are fixed at creation.
            if (!_videoWriter) {
                size_t width = CVPixelBufferGetWidth(pixelBuffer);
                size_t height = CVPixelBufferGetHeight(pixelBuffer);
                _videoWidth = width;
                _videoHeight = height;
                NSString *videoPath = [NSString stringWithUTF8String:(_outputDir + "/video.mp4").c_str()];
                [[NSFileManager defaultManager] removeItemAtPath:videoPath error:nil];
                NSURL *videoURL = [NSURL fileURLWithPath:videoPath];

                NSError *writerError = nil;
                _videoWriter = [[AVAssetWriter alloc] initWithURL:videoURL
                                                          fileType:AVFileTypeMPEG4
                                                             error:&writerError];
                if (!_videoWriter) {
                    perr("VROARSessionRecorderIOS: AVAssetWriter setup failed: %s",
                         writerError ? [writerError.localizedDescription UTF8String] : "unknown error");
                    _status = VROARRecordingStatus::IOError;
                    return;
                }

                NSDictionary *videoSettings = @{
                    AVVideoCodecKey: _hevc ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264,
                    AVVideoWidthKey: @(width),
                    AVVideoHeightKey: @(height),
                    AVVideoCompressionPropertiesKey: @{ AVVideoAverageBitRateKey: @(_bitrate) }
                };
                if (_hevc && ![_videoWriter canApplyOutputSettings:videoSettings forMediaType:AVMediaTypeVideo]) {
                    pinfo("VROARSessionRecorderIOS: HEVC refused at %zux%zu, recording H.264", width, height);
                    _hevc = false;
                    videoSettings = @{
                        AVVideoCodecKey: AVVideoCodecTypeH264,
                        AVVideoWidthKey: @(width),
                        AVVideoHeightKey: @(height),
                        AVVideoCompressionPropertiesKey: @{ AVVideoAverageBitRateKey: @(_bitrate) }
                    };
                }
                _videoWriterInput = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
                                                                        outputSettings:videoSettings];
                _videoWriterInput.expectsMediaDataInRealTime = YES;
                // Container-level only, like Android's setOrientationHint(90): frames
                // stay sensor-native so they still match session.jsonl's intrinsics.
                // Exact matrix; CGAffineTransformMakeRotation(M_PI_2) leaves 6.12e-17.
                _videoWriterInput.transform = CGAffineTransformMake(0, 1, -1, 0, 0, 0);

                NSDictionary *pixelBufferAttributes = @{
                    (id)kCVPixelBufferPixelFormatTypeKey: @(kExpectedPixelFormat),
                    (id)kCVPixelBufferWidthKey: @(width),
                    (id)kCVPixelBufferHeightKey: @(height)
                };
                _videoAdaptor = [AVAssetWriterInputPixelBufferAdaptor
                    assetWriterInputPixelBufferAdaptorWithAssetWriterInput:_videoWriterInput
                    sourcePixelBufferAttributes:pixelBufferAttributes];

                [_videoWriter addInput:_videoWriterInput];
                // Unchecked, a failed startWriting turns into one append error per
                // frame that never names the cause. Report it once and stop.
                if (![_videoWriter startWriting]) {
                    perr("VROARSessionRecorderIOS: startWriting failed (status=%ld, error=%s) — "
                         "skipping video for this session (session.jsonl still recorded)",
                         (long)_videoWriter.status,
                         _videoWriter.error ? [_videoWriter.error.localizedDescription UTF8String] : "none");
                    _videoDisabled = true;
                    _videoWriter = nil;
                    _videoWriterInput = nil;
                    _videoAdaptor = nil;
                } else {
                    [_videoWriter startSessionAtSourceTime:kCMTimeZero];
                }
            }

            if (!_videoDisabled && _videoWriterInput.readyForMoreMediaData) {
                double relativeSec = frame.timestamp - _startTimestamp;
                CMTime pts = CMTimeMakeWithSeconds(relativeSec, 1000000);
                appended = [_videoAdaptor appendPixelBuffer:pixelBuffer withPresentationTime:pts];
                if (!appended) {
                    // AVError's localizedDescription is useless here; the domain/code and
                    // underlying OSStatus identify it. Geometry too — a mismatch against
                    // the writer's fixed outputSettings is the usual cause.
                    NSError *e = _videoWriter.error;
                    NSError *underlying = e.userInfo[NSUnderlyingErrorKey];
                    perr("VROARSessionRecorderIOS: appendPixelBuffer failed — status=%ld "
                         "error=%s/%ld \"%s\" underlying=%s/%ld pts=%.4fs "
                         "buffer=%zux%zu fmt=%u planes=%zu writer=%zux%zu — "
                         "skipping video for the rest of this session",
                         (long)_videoWriter.status,
                         e ? [e.domain UTF8String] : "none", e ? (long)e.code : 0,
                         e ? [e.localizedDescription UTF8String] : "none",
                         underlying ? [underlying.domain UTF8String] : "none",
                         underlying ? (long)underlying.code : 0,
                         CMTimeGetSeconds(pts),
                         CVPixelBufferGetWidth(pixelBuffer), CVPixelBufferGetHeight(pixelBuffer),
                         (unsigned)CVPixelBufferGetPixelFormatType(pixelBuffer),
                         CVPixelBufferGetPlaneCount(pixelBuffer),
                         (size_t)_videoWidth, (size_t)_videoHeight);
                    _videoDisabled = true;
                }
            }
        }
    }

    // Poses pair with video frames by array position, so a frame that never reached
    // the encoder must not leave a pose behind. The exception is a session with no
    // video at all (writer failed, or an unexpected pixel format): nothing to pair
    // with, and the IMU/pose sidecar is still worth keeping on its own.
    // The header goes after the writer is made, so it names the codec the video
    // really has. Every other line is buffered and sorted at stop(), so it still
    // comes first in session.jsonl.
    writeHeaderIfNeeded(frame);

    bool videoActive = !_videoDisabled && !_loggedPixelFormatMismatch;
    if (!videoActive || appended) {
        writePoseLine(frame, iso);
    }
}

void VROARSessionRecorderIOS::recordStill(ARFrame *frame) {
    if (@available(iOS 16.0, *)) {
    } else {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_status != VROARRecordingStatus::Recording || !_stillsRequested || !frame || !frame.capturedImage) {
        return;
    }
    if (_stillPending >= kMaxPendingStills) {
        pwarn("VROARSessionRecorderIOS: %d stills still encoding, dropping this one", (int)_stillPending);
        return;
    }

    // Everything the line needs is read now, on the caller's thread; the block only
    // encodes and writes.
    VROMatrix4f transform = VROConvert::toMatrix4f(frame.camera.transform);
    VROMatrix4f rotationOnly = transform;
    rotationOnly[12] = 0; rotationOnly[13] = 0; rotationOnly[14] = 0;
    VROQuaternion q(rotationOnly);
    const float *m = transform.getArray();
    matrix_float3x3 K = frame.camera.intrinsics;
    CGSize res = frame.camera.imageResolution;
    int64_t tNs = (int64_t)(frame.timestamp * 1e9);
    int index = ++_stillCount;

    char nameBuf[64];
    snprintf(nameBuf, sizeof(nameBuf), "stills/still_%06d.jpg", index);
    std::string relative(nameBuf);
    char lineBuf[512];
    snprintf(lineBuf, sizeof(lineBuf),
        "{\"type\":\"still\",\"t\":%lld,\"file\":\"%s\","
        "\"intrinsics\":{\"fx\":%.4f,\"fy\":%.4f,\"cx\":%.4f,\"cy\":%.4f,\"width\":%d,\"height\":%d},"
        "\"orientation\":[%.6f,%.6f,%.6f,%.6f],\"position\":[%.6f,%.6f,%.6f]}",
        (long long)tNs, relative.c_str(),
        K.columns[0][0], K.columns[1][1], K.columns[2][0], K.columns[2][1],
        (int)res.width, (int)res.height, q.X, q.Y, q.Z, q.W, m[12], m[13], m[14]);
    std::string line(lineBuf);
    std::string path = _outputDir + "/" + relative;

    CVPixelBufferRef pixels = CVPixelBufferRetain(frame.capturedImage);
    _stillPending++;
    dispatch_async(_stillQueue, ^{
        static CIContext *context = nil;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            context = [CIContext contextWithOptions:nil];
        });
        // Sensor-native orientation, like video.mp4, so the intrinsics apply as written.
        CIImage *image = [CIImage imageWithCVPixelBuffer:pixels];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        NSData *jpeg = [context JPEGRepresentationOfImage:image
                                               colorSpace:srgb
                                                  options:@{ (id)kCGImageDestinationLossyCompressionQuality: @0.92 }];
        CGColorSpaceRelease(srgb);
        CVPixelBufferRelease(pixels);
        if (jpeg && [jpeg writeToFile:[NSString stringWithUTF8String:path.c_str()] atomically:NO]) {
            std::lock_guard<std::mutex> sidecarLock(_sidecarMutex);
            if (_sidecar.is_open()) {
                _bufferedLines.push_back({tNs, line});
                _stillWritten++;
            }
        } else {
            perr("VROARSessionRecorderIOS: could not write %s", path.c_str());
        }
        _stillPending--;
    });
}

#endif /* __IPHONE_OS_VERSION_MAX_ALLOWED >= 110000 */
