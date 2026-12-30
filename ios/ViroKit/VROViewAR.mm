//
//  VROViewAR.m
//  ViroRenderer
//
//  Created by Raj Advani on 5/31/17.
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

#import "VROViewAR.h"
#import "VRORenderer.h"
#include "VROARFrameiOS.h"
#import "VROARSceneController.h"
#import "VRORenderDelegateiOS.h"
#import "VROTime.h"
#import "VROEye.h"
#import "VRODriverOpenGLiOS.h"
#import "VROARSessioniOS.h" 
#import "VROARSessionInertial.h"
#import "VROARCamera.h"
#import "VROARAnchor.h"
#import "VROARFrame.h"
#import "VROConvert.h"
#import "VROARHitTestResult.h"
#import "VRONodeCamera.h"
#import "vr/gvr/capi/include/gvr_audio.h"
#import "VROARScene.h"
#import "VROChoreographer.h"
#import "VROInputControllerAR.h"
#import "VROProjector.h"
#import "VROWeakProxy.h"
#import "VROScreenAwakeHold.h"
#import "VROViewRecorder.h"
#import "VROARCameraInertial.h"
#import "VRODeviceUtil.h"
#import "VROCameraTexture.h"
#import "VROShaderFactory.h"
#import "VROShaderModifier.h"
#import "VROUniform.h"

static VROVector3f const kZeroVector = VROVector3f();

// ARKit's displayTransformForOrientation uses UIKit/Metal convention (y=0 at top of screen).
// Custom camera-texture shader modifiers compute screenUV from clip-space NDC (y=0 at bottom,
// OpenGL convention) and pass it directly to camera_image_transform without any Y-flip.
// Pre-compose a Y-flip so the transform accepts OpenGL UVs:
//   T'(x, y) = T(x, 1-y)  where T is the original UIKit-convention transform
//   a'=a  b'=b  c'=-c  d'=-d  tx'=c+tx  ty'=d+ty   (VROMatrix4f is column-major)
//
// NOTE: This must NOT be applied to the depth texture transform. The built-in depth
// shader modifiers (occlusion, debug) compute screenUV from gl_FragCoord and explicitly
// flip Y themselves, so they already provide UIKit-convention UVs to ar_depth_texture_transform.
static inline VROMatrix4f viroGLConvTransform(VROMatrix4f t) {
    VROMatrix4f m;               // default-constructed to identity
    m[0]  =  t[0];               // a
    m[1]  =  t[1];               // b
    m[4]  = -t[4];               // -c
    m[5]  = -t[5];               // -d
    m[12] =  t[4] + t[12];       // c + tx
    m[13] =  t[5] + t[13];       // d + ty
    return m;
}

@interface VROViewAR () {
    std::shared_ptr<VRORenderer> _renderer;
    std::shared_ptr<VROARSceneController> _sceneController;
    std::shared_ptr<VRORenderDelegateiOS> _renderDelegateWrapper;
    std::shared_ptr<VRODriverOpenGL> _driver;
    std::shared_ptr<VROSurface> _cameraBackground;
    std::shared_ptr<VROARSession> _arSession;
    std::shared_ptr<VRONode> _pointOfView;
    std::shared_ptr<VROInputControllerAR> _inputController;
    VROViewport _viewport;

    CADisplayLink *_displayLink;
    NSInteger _preferredFrameRate;
    VROScreenAwakeHold *_awakeHold;
    int _frame;
    VROWorldAlignment _worldAlignment;

    // Depth/occlusion shader modifiers and their state
    std::shared_ptr<VROShaderModifier> _depthDebugModifier;
    std::shared_ptr<VROShaderModifier> _occlusionModifier;
    bool _occlusionModifierAdded;
    bool _depthDebugModifierAdded;
    bool _depthDebugEnabled;
    float _depthDebugOpacity;
    VROMatrix4f _depthTextureTransform;
    VROMatrix4f _depthDebugTextureTransform;
    VROViewport _currentViewport;

    // Semantic debug overlay modifier and its state
    std::shared_ptr<VROShaderModifier> _semanticDebugModifier;
    bool _semanticDebugModifierAdded;
    bool _semanticDebugEnabled;
    VROMatrix4f _semanticTextureTransform; // getViewportToCameraImageTransform() — GL-convention (y=0 bottom)
}

@property (readwrite, nonatomic) VROTrackingType trackingType;

// Image Tracking Output
@property (readwrite, nonatomic) UITextView *trackerStatusText;
@property (readwrite, nonatomic) UIImageView *trackerOutputView;
@property (readwrite, nonatomic) UITextView *trackerOutputText;
@property (readwrite, nonatomic) CGFloat trackerViewScale;
@property (readwrite, nonatomic) CGFloat textHeight;

// Debug view for drawing with CoreGraphics
@property (readwrite, nonatomic) UIView *glassView;

@end

@implementation VROViewAR

@dynamic renderDelegate;
@dynamic sceneController;

#pragma mark - Initialization

- (instancetype)initWithCoder:(NSCoder *)coder {
    self = [super initWithCoder:coder];
    if (self) {
        _worldAlignment = VROWorldAlignment::Gravity;
        _viewport = VROViewport(-1, -1, -1, -1);
        VRORendererConfiguration config;
        [self initRenderer:config];
    }
    return self;
}

- (instancetype)initWithFrame:(CGRect)frame
                       config:(VRORendererConfiguration)config
                      context:(EAGLContext *)context
               worldAlignment:(VROWorldAlignment)worldAlignment {
    return [self initWithFrame:frame config:config context:context worldAlignment:worldAlignment trackingType:VROTrackingType::DOF6];
}

- (instancetype)initWithFrame:(CGRect)frame
                       config:(VRORendererConfiguration)config
                      context:(EAGLContext *)context
               worldAlignment:(VROWorldAlignment)worldAlignment
                 trackingType:(VROTrackingType)trackingType {
    self = [super initWithFrame:frame context:context];
    if (self) {
        _worldAlignment = worldAlignment;
        _trackingType = trackingType;
        _viewport = VROViewport(-1, -1, -1, -1);
        if (_trackingType == VROTrackingType::Front) {
            _cameraPosition = VROCameraPosition::Front;
        } else {
            _cameraPosition = VROCameraPosition::Back;
        }
        [self initRenderer:config];
    }
    return self;
}

- (void)setFrame:(CGRect)frame {
    [super setFrame:frame];
    
    // If the frame changes, then update the _camera background to match
    if (_cameraBackground) {
        _cameraBackground->setX(self.frame.size.width * self.contentScaleFactor / 2.0);
        _cameraBackground->setY(self.frame.size.height * self.contentScaleFactor / 2.0);
        _cameraBackground->setWidth(self.frame.size.width * self.contentScaleFactor);
        _cameraBackground->setHeight(self.frame.size.height * self.contentScaleFactor);
    }

    if (_inputController) {
        _inputController->setViewportSize(self.frame.size.width * self.contentScaleFactor,
                                          self.frame.size.height * self.contentScaleFactor);
    }

    if (_trackerOutputView) {
        float width = self.frame.size.width * _trackerViewScale;
        float height = self.frame.size.height * _trackerViewScale;
        _trackerOutputView.frame = CGRectMake(self.frame.size.width - width, self.frame.size.height - height, width, height);
    }
    
    if (_trackerOutputText) {
        _trackerOutputText.frame = CGRectMake(0, self.frame.size.height - _textHeight, self.frame.size.width, _textHeight);

    }
}

- (void)initRenderer:(VRORendererConfiguration)config {
    VROPlatformSetType(VROPlatformType::iOSARKit);
    if (!self.context) {
        EAGLContext *context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
        self.context = context;
    }
    VROPlatformSetEAGLContext(self.context);
    VROThreadRestricted::setThread(VROThreadName::Renderer);
    
    /*
     Setup the GLKView.
     */
    self.enableSetNeedsDisplay = NO;
    self.drawableColorFormat = GLKViewDrawableColorFormatSRGBA8888;
    self.drawableStencilFormat = GLKViewDrawableStencilFormat8;
    self.drawableDepthFormat = GLKViewDrawableDepthFormat16;
    if (config.enableMultisampling) {
        self.drawableMultisample = GLKViewDrawableMultisample4X;
    }
    
    [EAGLContext setCurrentContext:self.context];

    /*
     Setup the animation loop for the GLKView.
     */
    VROWeakProxy *proxy = [VROWeakProxy weakProxyForObject:self];
    _displayLink = [CADisplayLink displayLinkWithTarget:proxy selector:@selector(display)];
    [_displayLink addToRunLoop:[NSRunLoop currentRunLoop] forMode:NSRunLoopCommonModes];

    [self setPreferredFrameRate:_preferredFrameRate];

#if VRO_POSEMOJI
    VRODeviceUtil *device = [[VRODeviceUtil alloc] init];
    if (![device isBionicA12]) {
        _displayLink.preferredFramesPerSecond = 30;
    }
#endif

    /*
     Setup notifications.
     */
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(orientationDidChange:)
                                                 name:UIApplicationDidChangeStatusBarOrientationNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(applicationWillResignActive:)
                                                 name:UIApplicationWillResignActiveNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(applicationDidBecomeActive:)
                                                 name:UIApplicationDidBecomeActiveNotification
                                               object:nil];
    
    /*
     Create Viro renderer objects.
     */
    _driver = std::make_shared<VRODriverOpenGLiOS>(self, self.context);
    _frame = 0;
    _occlusionModifierAdded = false;
    _depthDebugModifierAdded = false;
    _depthDebugEnabled = false;
    _depthDebugOpacity = 0.5f;
    _semanticDebugModifierAdded = false;
    _semanticDebugEnabled = false;

    _inputController = std::make_shared<VROInputControllerAR>(self.frame.size.width * self.contentScaleFactor,
                                                              self.frame.size.height * self.contentScaleFactor,
                                                              _driver);

    _renderer = std::make_shared<VRORenderer>(config, _inputController);
    
    /*
     Set up the Audio Session properly for recording and playing back audio. We need
     to do this *AFTER* we init _gvrAudio (in driver construction), because it resets
     some setting, else audio recording won't work.
     */
#if !VRO_POSEMOJI
    AVAudioSession *session = [AVAudioSession sharedInstance];
    [session setCategory:AVAudioSessionCategoryPlayAndRecord
                    mode:AVAudioSessionModeVideoRecording
                 options:AVAudioSessionCategoryOptionDefaultToSpeaker
                   error:nil];
    [session setActive:YES error:nil];
#endif
    /*
     Create AR session checking if an ARKit class and one of our classes have been defined. If not, then load VROARSessionInertial,
     otherwise create a VROARSessioniOS w/ 6DOF tracking.
     */
    if (NSClassFromString(@"ARSession") == nil) {
        _arSession = std::make_shared<VROARSessionInertial>(VROTrackingType::DOF3, _driver);
    } else if (_trackingType == VROTrackingType::Front || _trackingType == VROTrackingType::PrerecordedVideo) {
        _arSession = std::make_shared<VROARSessionInertial>(_trackingType, _driver);
    } else {
        _arSession = std::make_shared<VROARSessioniOS>(_trackingType, _worldAlignment, _driver);
    }

    _arSession->setOrientation(VROConvert::toCameraOrientation([self currentInterfaceOrientation]));
    _inputController->setSession(std::dynamic_pointer_cast<VROARSession>(_arSession));
    
    /*
     Set the point of view to a special node that will follow the user's
     real position.
     */
    _pointOfView = std::make_shared<VRONode>();
    _pointOfView->setCamera(std::make_shared<VRONodeCamera>());
    _renderer->setPointOfView(_pointOfView);
    
    UIRotationGestureRecognizer *rotateGesture = [[UIRotationGestureRecognizer alloc] initWithTarget:self action:@selector(handleRotate:)];
    [rotateGesture setDelegate:self];
    [self addGestureRecognizer:rotateGesture];

    UIPinchGestureRecognizer *pinchGesture = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(handlePinch:)];
    [pinchGesture setDelegate:self];
    [self addGestureRecognizer:pinchGesture];

    /*
     Use a pan gesture instead of a 0 second long press gesture recoginizer because
     it seems to play better with the other two recoginizers
     */
    UIPanGestureRecognizer *panGesture = [[UIPanGestureRecognizer alloc] initWithTarget:self
                                                                                 action:@selector(handleLongPress:)];
    [panGesture setDelegate:self];
    [self addGestureRecognizer:panGesture];

    UITapGestureRecognizer *tapGesture = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(handleTap:)];
    [tapGesture setDelegate:self];
    [self addGestureRecognizer:tapGesture];
    
    self.viewRecorder = [[VROViewRecorder alloc] initWithView:self renderer:_renderer driver:_driver];
}

#pragma mark Gesture handlers

/*
 Where a gesture is in this view, in viewport pixels. It must be asked of this view:
 locationInView:nil answers in the window's base coordinates, which do not turn with the
 interface and do not start where the view does, so in landscape, or in a view that does not
 fill the window, the ray went through another point than the finger (viro#518).
 */
- (VROVector3f)viewportPositionOf:(UIGestureRecognizer *)recognizer {
    CGPoint location = [recognizer locationInView:self];
    return VROVector3f(location.x * self.contentScaleFactor, location.y * self.contentScaleFactor);
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)otherGestureRecognizer {
    if ([gestureRecognizer isKindOfClass:[UIPanGestureRecognizer class]] || [otherGestureRecognizer isKindOfClass:[UIPanGestureRecognizer class]]) {
        return NO;
    }
    return YES;
}

- (void)handleRotate:(UIRotationGestureRecognizer *)recognizer {
    if (!_inputController) {
        return;
    }
    VROVector3f viewportTouchPos = [self viewportPositionOf:recognizer];
    
    if(recognizer.state == UIGestureRecognizerStateBegan) {
        _inputController->onRotateStart(viewportTouchPos);
    } else if(recognizer.state == UIGestureRecognizerStateChanged) {
        // Note: we need to "negate" the rotation because the value returned is "opposite" of our platform.
        _inputController->onRotate(-recognizer.rotation); // already in radians
    } else if(recognizer.state == UIGestureRecognizerStateEnded ||
              recognizer.state == UIGestureRecognizerStateCancelled) {
        // A cancelled gesture (an incoming call, a system gesture) ends like a lifted finger.
        _inputController->onRotateEnd();
    }
}

- (void)handlePinch:(UIPinchGestureRecognizer *)recognizer {
    if (!_inputController) {
        return;
    }
    VROVector3f viewportTouchPos = [self viewportPositionOf:recognizer];
  
    if(recognizer.state == UIGestureRecognizerStateBegan) {
        _inputController->onPinchStart(viewportTouchPos);
    } else if(recognizer.state == UIGestureRecognizerStateChanged) {
        _inputController->onPinchScale(recognizer.scale);
    } else if(recognizer.state == UIGestureRecognizerStateEnded ||
              recognizer.state == UIGestureRecognizerStateCancelled) {
        // A cancelled gesture (an incoming call, a system gesture) ends like a lifted finger.
        _inputController->onPinchEnd();
    }
}

- (void)handleLongPress:(UIPanGestureRecognizer *)recognizer {
    if (!_inputController) {
        return;
    }
    
    VROVector3f viewportTouchPos = [self viewportPositionOf:recognizer];
    
    if (recognizer.state == UIGestureRecognizerStateBegan) {
        _inputController->onScreenTouchDown(viewportTouchPos);
    } else if (recognizer.state == UIGestureRecognizerStateEnded) {
        _inputController->onScreenTouchUp(viewportTouchPos);
    } else if (recognizer.state == UIGestureRecognizerStateCancelled) {
        // Cancelled is not a move: end the touch without a click so a drag does not stay live.
        _inputController->onScreenTouchCancel(viewportTouchPos);
    } else if (recognizer.state == UIGestureRecognizerStateChanged) {
        _inputController->onScreenTouchMove(viewportTouchPos);
    }
}

- (void)handleTap:(UITapGestureRecognizer *)recognizer {
    if (!_inputController) {
        return;
    }
    
    VROVector3f viewportTouchPos = [self viewportPositionOf:recognizer];
    
    if (recognizer.state == UIGestureRecognizerStateRecognized) {
        _inputController->onScreenTouchDown(viewportTouchPos);
        _inputController->onScreenTouchUp(viewportTouchPos);
    }
}

- (void)didMoveToWindow {
    [super didMoveToWindow];
    _awakeHold = [VROScreenAwakeHold holdForView:self current:_awakeHold];
}

- (void)dealloc {
    // Invalidate display link first to stop render loop
    if (_displayLink) {
        [_displayLink invalidate];
        _displayLink = nil;
    }

    // Ensure all GL resources are cleaned up if not already done
    // This acts as a safety net in case deleteGL wasn't called
    if (_renderer || _driver || _arSession) {
        [self deleteGL];
    }

    // Clear thread restriction
    VROThreadRestricted::unsetThread();

    // Remove notification observers
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)deleteGL {
    // Everything below deletes GL objects, and GL deletes act on whatever context is current.
    // When a navigator is remounted, the new view has already made its own context current by
    // the time this one is torn down, so without the switch these deletes freed the new view's
    // textures and buffers that share a name (glyph atlases first: the text came back garbled).
    EAGLContext *previousContext = [EAGLContext currentContext];
    BOOL switchContext = self.context != nil && previousContext != self.context;
    if (switchContext) {
        [EAGLContext setCurrentContext:self.context];
    }

    // Stop receiving UIApplication lifecycle notifications as soon as teardown begins.
    // Otherwise a background/foreground transition after the AR scene is navigated away
    // (but before this view is fully deallocated) delivers applicationWillResignActive: to
    // a torn-down view — touching a freed display link / AR session, or crashing with
    // "unrecognized selector sent to deallocated instance" (GitHub #399). dealloc also
    // removes observers; removeObserver:self is idempotent so the double-remove is safe.
    [[NSNotificationCenter defaultCenter] removeObserver:self];

    // Likewise stop delivering gesture actions. The recognizers added in initRenderer target
    // self and every handler dereferences _inputController, which is reset below. A gesture
    // still in flight when the view is torn down (a pan cancelled by the removal, a tap that
    // lands during the same run loop) would otherwise call into a null controller:
    // EXC_BAD_ACCESS in handleLongPress: / VROInputControllerAR::onScreenTouchDown.
    for (UIGestureRecognizer *recognizer in [self.gestureRecognizers copy]) {
        [self removeGestureRecognizer:recognizer];
    }

    // Clean up view recorder first. Release it too: it holds the renderer and driver, and
    // anything left to .cxx_destruct is deleted after the context is restored below.
    [self.viewRecorder deleteGL];
    self.viewRecorder = nil;

    // Reset shader modifiers to release GPU shader resources
    _depthDebugModifier.reset();
    _occlusionModifier.reset();
    _occlusionModifierAdded = false;
    _depthDebugModifierAdded = false;

    // Reset camera background surface (holds camera texture)
    _cameraBackground.reset();

    // Clean up scene controller and its node tree
    if (_sceneController) {
        if (_sceneController->getScene()) {
            // CRITICAL: Remove all children FIRST to release their shared_ptrs
            // This must happen BEFORE deleteGL to actually destroy the objects
            _sceneController->getScene()->getRootNode()->removeAllChildren();

            // Now call deleteGL to release GPU resources
            _sceneController->getScene()->getRootNode()->deleteGL();
        }
        _sceneController.reset();
    }

    // Reset render delegate wrapper
    _renderDelegateWrapper.reset();

    // Reset input controller
    _inputController.reset();

    // Reset point of view node
    _pointOfView.reset();

    // Reset renderer (holds significant GPU state including frame synchronizer,
    // choreographer, and cached rendering state)
    _renderer.reset();

    // Pause and reset AR session
    if (_arSession) {
        _arSession->pause();
        _arSession.reset();
    }

    // Reset driver LAST as other objects may have dependencies on it
    // The driver holds the OpenGL context state, texture caches, and GPU resources
    _driver.reset();

    if (switchContext) {
        [EAGLContext setCurrentContext:previousContext];
    }
}

- (void)setPreferredFrameRate:(NSInteger)framesPerSecond {
    _preferredFrameRate = MAX(0, framesPerSecond);
    if (@available(iOS 15.0, *)) {
        float rate = MIN(_preferredFrameRate, UIScreen.mainScreen.maximumFramesPerSecond);
        // Apple asks for 80 to 120 to reach 120.
        _displayLink.preferredFrameRateRange =
            rate > 0 ? CAFrameRateRangeMake(MIN(rate, 80), rate, rate) : CAFrameRateRangeDefault;
    } else {
        _displayLink.preferredFramesPerSecond = _preferredFrameRate;
    }
}

- (void)setPaused:(BOOL)paused {
    [_displayLink setPaused:paused];
}

- (BOOL)setShadowsEnabled:(BOOL)enabled {
    return _renderer->setShadowsEnabled(enabled);
}

- (BOOL)setHDREnabled:(BOOL)enabled {
    return _renderer->setHDREnabled(enabled);
}

- (BOOL)setPBREnabled:(BOOL)enabled {
    return _renderer->setPBREnabled(enabled);
}

- (BOOL)setBloomEnabled:(BOOL)enabled {
    return _renderer->setBloomEnabled(enabled);
}

- (VROVector3f)unprojectPoint:(VROVector3f)point {
    return _renderer->unprojectPoint(point);
}

- (VROVector3f)projectPoint:(VROVector3f)point {
    return _renderer->projectPoint(point);
}

#pragma mark - Recording and Screenshots

- (void)startVideoRecording:(NSString *)fileName
           saveToCameraRoll:(BOOL)saveToCamera
                 errorBlock:(VROViewRecordingErrorBlock)errorBlock {
    [self.viewRecorder startVideoRecording:fileName saveToCameraRoll:saveToCamera errorBlock:errorBlock];
}

- (void)startVideoRecording:(NSString *)fileName
              withWatermark:(UIImage *)watermarkImage
                  withFrame:(CGRect)watermarkFrame
           saveToCameraRoll:(BOOL)saveToCamera
                 errorBlock:(VROViewRecordingErrorBlock)errorBlock {
    [self.viewRecorder startVideoRecording:fileName withWatermark:watermarkImage withFrame:watermarkFrame saveToCameraRoll:saveToCamera errorBlock:errorBlock];
}

- (void)startVideoRecording:(NSString *)fileName
                    gifFile:(NSString *)gifFile
              withWatermark:(UIImage *)watermarkImage
                  withFrame:(CGRect)watermarkFrame
           saveToCameraRoll:(BOOL)saveToCamera
                 errorBlock:(VROViewRecordingErrorBlock)errorBlock {
    [self.viewRecorder startVideoRecording:fileName gifFile:gifFile withWatermark:watermarkImage withFrame:watermarkFrame saveToCameraRoll:saveToCamera errorBlock:errorBlock];
}

- (void)stopVideoRecordingWithHandler:(VROViewWriteMediaFinishBlock)completionHandler {
    [self.viewRecorder stopVideoRecordingWithHandler:completionHandler];
}

- (void)stopVideoRecordingWithHandler:(VROViewWriteMediaFinishBlock)completionHandler mergeAudioTrack:(NSURL *)audioPath {
    [self.viewRecorder stopVideoRecordingWithHandler:completionHandler mergeAudioTrack:audioPath];
}

- (void)takeScreenshot:(NSString *)fileName
      saveToCameraRoll:(BOOL)saveToCamera
 withCompletionHandler:(VROViewWriteMediaFinishBlock)completionHandler {
    [self.viewRecorder takeScreenshot:fileName saveToCameraRoll:saveToCamera withCompletionHandler:completionHandler];
}

#pragma mark - AR Functions

- (std::vector<std::shared_ptr<VROARHitTestResult>>)performARHitTest:(VROVector3f)ray {
    // check that the ray is in front of the camera
    VROVector3f cameraForward = _renderer->getCamera().getForward();
    if (cameraForward.dot(ray) <= 0) {
        return {};
    }
    
    VROVector3f worldPoint = _renderer->getCamera().getPosition() + ray.normalize();
    VROVector3f screenPoint = _renderer->projectPoint(worldPoint);

    return [self performARHitTestWithPoint:screenPoint.x y:screenPoint.y];
}

- (std::vector<std::shared_ptr<VROARHitTestResult>>)performARHitTestWithPoint:(int)x y:(int)y {
    int viewportArr[4] = {0, 0,
        (int) (self.bounds.size.width  * self.contentScaleFactor),
        (int) (self.bounds.size.height * self.contentScaleFactor)};

    // check the 2D point, perform and return the results from the AR hit test
    std::unique_ptr<VROARFrame> &frame = _arSession->getLastFrame();
    if (frame && x >= 0 && x <= viewportArr[2] && y >= 0 && y <= viewportArr[3]) {
        std::vector<std::shared_ptr<VROARHitTestResult>> results = frame->hitTest(x, y,
                                                                 { VROARHitTestResultType::ExistingPlaneUsingExtent,
                                                                     VROARHitTestResultType::ExistingPlane,
                                                                     VROARHitTestResultType::EstimatedHorizontalPlane,
                                                                     VROARHitTestResultType::FeaturePoint });
        return results;
    }

    return {};
}

- (std::shared_ptr<VROARSession>)getARSession {
    return _arSession;
}

#pragma mark - Settings and Notifications

/*
 The interface orientation, read from this view's own window scene.

 UIApplication.statusBarOrientation is deprecated and, in a scene-based app,
 returns UIInterfaceOrientationUnknown. VROConvert::toCameraOrientation maps
 anything it does not recognise to PortraitUpsideDown, so reading it there
 renders the entire AR view, camera and content alike, 180 degrees out.

 self.window is nil while the view is still being assembled, so fall back to the
 first foreground-active window scene, and to Portrait if there is not one yet;
 orientationDidChange corrects it as soon as there is.
 */
- (UIInterfaceOrientation)currentInterfaceOrientation {
    UIWindowScene *windowScene = self.window.windowScene;
    if (windowScene == nil) {
        for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
            if ([scene isKindOfClass:[UIWindowScene class]] &&
                scene.activationState == UISceneActivationStateForegroundActive) {
                windowScene = (UIWindowScene *)scene;
                break;
            }
        }
    }
    if (windowScene != nil && windowScene.interfaceOrientation != UIInterfaceOrientationUnknown) {
        return windowScene.interfaceOrientation;
    }
    return UIInterfaceOrientationPortrait;
}

- (void)orientationDidChange:(NSNotification *)notification {
    if (_arSession) {
        // the _cameraBackground will be updated if/when the frame is actually set.
        _arSession->setOrientation(VROConvert::toCameraOrientation([self currentInterfaceOrientation]));
    }
}

- (void)applicationWillResignActive:(NSNotification *)notification {
    if (_displayLink) { _displayLink.paused = YES; }
    if (_arSession) { _arSession->pause(); }
}

- (void)applicationDidBecomeActive:(NSNotification *)notification {
    if (_displayLink) { _displayLink.paused = NO; }
    if (_arSession) { _arSession->run(); }
}

- (void)setRenderDelegate:(id<VRORenderDelegate>)renderDelegate {
    _renderDelegateWrapper = std::make_shared<VRORenderDelegateiOS>(renderDelegate);
    _renderer->setDelegate(_renderDelegateWrapper);
}

- (void)setARSessionDelegate:(std::shared_ptr<VROARSessionDelegate>)delegate {
    _arSession->setDelegate(delegate);
}

- (void)setVrMode:(BOOL)enabled {
    // No-op in AR mode
}

- (void)setDebugHUDEnabled:(BOOL)enabled {
    _renderer->setDebugHUDEnabled(enabled);
}

- (NSString *)getPlatform {
    return @"ar";
}

- (NSString *)getHeadset {
    // nil after deleteGL, which resets the controller; a late call from JS must not crash.
    if (!_inputController) {
        return nil;
    }
    return [NSString stringWithUTF8String:_inputController->getHeadset().c_str()];
}

- (NSString *)getController {
    if (!_inputController) {
        return nil;
    }
    return [NSString stringWithUTF8String:_inputController->getController().c_str()];
}

- (void)setDebugDrawDelegate:(NSObject<VRODebugDrawDelegate> *)debugDrawDelegate {
    self.glassView = [[VROGlassView alloc] initWithFrame:self.bounds delegate:debugDrawDelegate];
    [self addSubview:self.glassView];
}

#pragma mark - Camera

- (void)setPointOfView:(std::shared_ptr<VRONode>)node {
    self.renderer->setPointOfView(node);
}

#pragma mark - Scene Loading

- (void)setSceneController:(std::shared_ptr<VROSceneController>)sceneController {
    [self setSceneController:sceneController duration:0 timingFunction:VROTimingFunctionType::EaseIn];
}

- (void)setSceneController:(std::shared_ptr<VROSceneController>)sceneController
                  duration:(float)seconds
            timingFunction:(VROTimingFunctionType)timingFunctionType {
    _sceneController = std::dynamic_pointer_cast<VROARSceneController>(sceneController);
    passert_msg (_sceneController != nullptr, "AR View requires an AR Scene Controller!");

    _renderer->setSceneController(sceneController, seconds, timingFunctionType, _driver);

    std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(_sceneController->getScene());
    passert_msg (arScene != nullptr, "AR View requires an AR Scene!");
    
    _arSession->setScene(arScene);
    _arSession->setDelegate(arScene->getSessionDelegate());
    arScene->setARSession(_arSession);
    arScene->addNode(_pointOfView);
    arScene->setDriver(_driver);

    // Reset the camera background for the new scene
    _cameraBackground.reset();
}

#pragma mark - Getters

- (std::shared_ptr<VROFrameSynchronizer>)frameSynchronizer {
    return _renderer->getFrameSynchronizer();
}

- (std::shared_ptr<VRORenderer>)renderer {
    return _renderer;
}

- (std::shared_ptr<VROChoreographer>)choreographer {
    return _renderer->getChoreographer();
}

#pragma mark - Rendering

- (void)drawRect:(CGRect)rect {
    // Clear error state
    GL ();
    
    @autoreleasepool {
        [self renderFrame];
    }

    if (_glassView) {
        [_glassView setNeedsDisplay];
    }
    
    ++_frame;
    ALLOCATION_TRACKER_PRINT();
}

- (void)renderFrame {
    if (!_arSession) {
        return;
    }
    
    /*
     Setup GL state.
     */
    glEnable(GL_DEPTH_TEST);    
    _driver->setCullMode(VROCullMode::Back);
    
    VROViewport viewport;
    if (_viewport.getWidth() == -1) {
        viewport = VROViewport(0, 0,
                               self.bounds.size.width  * self.contentScaleFactor,
                               self.bounds.size.height * self.contentScaleFactor);
    } else {
        viewport = _viewport;
    }
    _currentViewport = viewport;
    
    /*
     Attempt to initialize the ARSession if we have not yet done so.
     */
    if (_sceneController) {
        if (!_cameraBackground) {
            [self initARSessionWithViewport:viewport scene:_sceneController->getScene()];
        }
    }

    /*
     The viewport can be 0, if say in React Native, the user accidentally messes up their
     styles and React Native lays the view out with 0 width or height. No use rendering
     in this case.
     */
    if (viewport.getWidth() == 0 || viewport.getHeight() == 0) {
        return;
    }

    /*
     If the ARSession is not yet ready, render black.
     */
    if (!_arSession->isReady()) {
        [self renderWithoutTracking:viewport];
        return;
    }
    
    /*
     ARSession is ready (meaning at least one frame has been produced).
     */
    _arSession->setViewport(viewport);
    
    /*
     When using the front-facing camera with preview layer, we don't use our own background;
     instead the camera is rendered via an AVCaptureVideoPreviewLayer.
     */
    if (!_sceneController->getScene()->getRootNode()->getBackground() &&
        (_trackingType != VROTrackingType::Front || !kInertialRenderCameraUsingPreviewLayer)) {
        _sceneController->getScene()->getRootNode()->setBackground(_cameraBackground);
    }

    /*
     Retrieve transforms from the AR session.
     */
    const std::unique_ptr<VROARFrame> &frame = _arSession->updateFrame();
    const std::shared_ptr<VROARCamera> camera = frame->getCamera();

    /*
     Update the AR camera background transform (maps the camera background to our scene).
     If we're in front-facing mode, we also have to mirror the camera background.
     */
    VROMatrix4f backgroundTransform = frame->getViewportToCameraImageTransform();
    if (_trackingType == VROTrackingType::Front) {
        VROMatrix4f mirrorX;
        mirrorX.scale(-1, 1, 1);
        backgroundTransform = mirrorX * backgroundTransform;
    }
    _cameraBackground->setTexcoordTransform(backgroundTransform);
    // Convert to GL convention (y=0 bottom) so the masking shader can use gl_FragCoord directly
    // without a Y-flip. viroGLConvTransform bakes in the flip, same pattern as setCameraImageTransform.
    _semanticTextureTransform = viroGLConvTransform(backgroundTransform);
    _renderer->setSemanticTextureTransform(_semanticTextureTransform);

    /*
     Update occlusion settings on the camera background.
     */
    [self updateBackgroundOcclusionWithFrame:frame];

    /*
     Update semantic debug overlay on the camera background.
     */
    [self updateBackgroundSemanticsDebug];

    /*
     Notify the current ARScene with the ARCamera's tracking state.
     */
    if (_sceneController) {
        std::shared_ptr<VROARScene> arScene = std::dynamic_pointer_cast<VROARScene>(_sceneController->getScene());
        passert_msg (arScene != nullptr, "AR View requires an AR Scene!");
        arScene->setTrackingState(camera->getTrackingState(), camera->getLimitedTrackingStateReason(), false);
    }

    /*
     Render the scene.
     */
    [self renderWithTracking:camera withFrame:frame withViewport:viewport];

    /*
     Notify scene of the updated ambient light estimates.
     */
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(_arSession->getScene());
    scene->updateAmbientLight(frame->getAmbientLightIntensity(), frame->getAmbientLightColor());

    /*
     Notify the scene once depth (LiDAR or monocular) first becomes available, so the
     app knows hit tests can now return DepthPoints. notifyDepthReady() is one-shot.
     */
    if (frame->hasDepthData()) {
        scene->notifyDepthReady();
    }
}

- (void)renderWithTracking:(const std::shared_ptr<VROARCamera>) camera
                 withFrame:(const std::unique_ptr<VROARFrame> &) frame
              withViewport:(VROViewport)viewport {
    VROFieldOfView fov;
    VROMatrix4f projection = camera->getProjection(viewport, kZNear, _renderer->getFarClippingPlane(), &fov);
    VROMatrix4f rotation = camera->getRotation();
    VROVector3f position = camera->getPosition();

    // Set up occlusion depth texture if occlusion is enabled
    VROOcclusionMode occlusionMode = _arSession->getOcclusionMode();
    std::shared_ptr<VROTexture> depthTexture = nullptr;
    VROMatrix4f depthTextureTransform = VROMatrix4f::identity();

    // Check if we have any depth texture (LiDAR or Monocular)
    // Note: frame->hasDepthData() only checks for LiDAR, so we explicitly try getDepthTexture()
    if (occlusionMode != VROOcclusionMode::Disabled) {
        depthTexture = frame->getDepthTexture();
        if (depthTexture) {
            // Do NOT apply viroGLConvTransform here. The depth shader modifiers
            // (createOcclusionMaskModifier / createDepthDebugModifier) compute screenUV
            // as gl_FragCoord / viewport and then explicitly flip Y:
            //   screenUV.y = 1.0 - screenUV.y
            // That puts screenUV in UIKit convention (y=0 at top), which is exactly
            // what getDepthTextureTransform() expects. Wrapping with viroGLConvTransform
            // would apply a second Y-flip, shifting the depth sample to the wrong
            // vertical position (the mispositioning bug introduced by commit 7115d7fb).
            depthTextureTransform = frame->getDepthTextureTransform();

            // Ensure the depth texture is uploaded to GPU before rendering
            if (!depthTexture->isHydrated()) {
                depthTexture->prewarm(_driver);
            }

        }
    }

    // Store for debug modifier uniform binders
    _depthTextureTransform = depthTextureTransform;
    // Debug transform: no ScaleFill crop → full-screen coverage (monocular-only difference)
    if (depthTexture) {
        _depthDebugTextureTransform = frame->getDepthDebugTextureTransform();
    } else {
        _depthDebugTextureTransform = VROMatrix4f::identity();
    }

    // CRITICAL: Set occlusion info on the render context BEFORE prepareFrame
    // so that shader capability keys include arOcclusion during scene traversal.
    _renderer->setOcclusionMode(occlusionMode);
    _renderer->setDepthTexture(depthTexture);
    _renderer->setDepthTextureTransform(depthTextureTransform);
    _renderer->setDepthIsMonocular(depthTexture != nullptr && [self isPreferMonocularDepth]);

    // Expose live camera feed to shader modifiers via 'camera_texture' sampler
    _renderer->setCameraBackgroundTexture(_arSession->getCameraBackgroundTexture());
    _renderer->setCameraImageTransform(viroGLConvTransform(frame->getViewportToCameraImageTransform()));

    // Semantic texture: provided by ARCore SDK on iOS (ARCore/Semantics pod required).
    // Returns nullptr if semantic mode is not enabled or device/pod is unavailable.
    _renderer->setSemanticTexture(_arSession->getSemanticTexture());
    // Confidence texture: iOS returns a 1×1 white fallback (hard edges); Android provides
    // real per-pixel confidence for smooth alpha blend at segmentation boundaries.
    _renderer->setSemanticConfidenceTexture(_arSession->getSemanticConfidenceTexture());

    _renderer->moveDevicePointOfView(_pointOfView, position);
    _renderer->prepareFrame(_frame, viewport, fov, rotation, projection, _driver);

    _renderer->renderEye(VROEyeType::Monocular, _renderer->getLookAtMatrix(), projection, viewport, _driver);
    _renderer->renderHUD(VROEyeType::Monocular, VROMatrix4f::identity(), projection, _driver);
    _renderer->endFrame(_driver);
}

/*
 Render black while waiting for the AR session to initialize.
 */
- (void)renderWithoutTracking:(VROViewport)viewport {
    VROFieldOfView fov = _renderer->computeUserFieldOfView(viewport.getWidth(), viewport.getHeight());
    VROMatrix4f projection = fov.toPerspectiveProjection(kZNear, _renderer->getFarClippingPlane());

    _renderer->prepareFrame(_frame, viewport, fov, VROMatrix4f::identity(), projection, _driver);
    _renderer->renderEye(VROEyeType::Monocular, _renderer->getLookAtMatrix(), projection, viewport, _driver);
    _renderer->renderHUD(VROEyeType::Monocular, VROMatrix4f::identity(), projection, _driver);
    _renderer->endFrame(_driver);
}

- (void)updateBackgroundOcclusionWithFrame:(const std::unique_ptr<VROARFrame> &)frame {
    std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];

    // Check if we have depth data available for debug visualization
    // NOTE: Occlusion is now handled on 3D objects via the shader factory, not on the background.
    // The background camera image should NOT write to the depth buffer.
    std::shared_ptr<VROTexture> depthTexture = frame->getDepthTexture();
    bool hasDepth = (depthTexture != nullptr);

    // Only add depth debug visualization if enabled and depth data is available
    bool needsDebugVisualization = _depthDebugEnabled && depthTexture;

    if (needsDebugVisualization) {
        // Hydrate the depth texture so it's uploaded to the GPU
        if (!depthTexture->isHydrated()) {
            depthTexture->prewarm(_driver);
        }

        // Debug modifier now uses ar_occlusion_depth_texture (global ARDepthMap binding)
        // No need to set depth texture on the material's AO slot.

        // Add the debug modifier if not already added
        if (!_depthDebugModifierAdded) {
            _depthDebugModifier = VROShaderFactory::createDepthDebugModifier();

            // Bind the opacity uniform dynamically
            __weak VROViewAR *weakSelf = self;
            _depthDebugModifier->setUniformBinder("depth_debug_opacity", VROShaderProperty::Float,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    VROViewAR *strongSelf = weakSelf;
                    if (strongSelf) {
                        uniform->setFloat(strongSelf->_depthDebugEnabled ? strongSelf->_depthDebugOpacity : 0.0f);
                    } else {
                        uniform->setFloat(0.0f);
                    }
                });

            // Bind viewport size and depth transform directly on the modifier.
            // These are normally bound by bindOcclusionUniforms via the render context,
            // but the camera background may not go through that path reliably.
            _depthDebugModifier->setUniformBinder("ar_viewport_size", VROShaderProperty::Vec3,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    VROViewAR *strongSelf = weakSelf;
                    if (strongSelf) {
                        VROVector3f size((float)strongSelf->_currentViewport.getWidth(),
                                        (float)strongSelf->_currentViewport.getHeight(), 0.0f);
                        uniform->setVec3(size);
                    }
                });

            _depthDebugModifier->setUniformBinder("ar_depth_texture_transform", VROShaderProperty::Mat4,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    VROViewAR *strongSelf = weakSelf;
                    if (strongSelf) {
                        // Use the no-crop debug transform so depth fills the full
                        // screen without magenta bands at the ScaleFill coverage edges.
                        uniform->setMat4(strongSelf->_depthDebugTextureTransform);
                    }
                });

            material->addShaderModifier(_depthDebugModifier);
            _depthDebugModifierAdded = true;
        }
    } else {
        // Remove depth debug modifier if it was added
        if (_depthDebugModifierAdded && _depthDebugModifier) {
            material->removeShaderModifier(_depthDebugModifier);
            _depthDebugModifier.reset();
            _depthDebugModifierAdded = false;
            material->getAmbientOcclusion().setTexture(nullptr);
        }
    }

    // Background camera should NEVER write to depth buffer.
    // Occlusion is handled per-3D-object in the fragment shader via the occlusion mask modifier
    // which is automatically added by VROShaderFactory when arOcclusion capability is enabled.
    material->setWritesToDepthBuffer(false);
}

- (void)updateBackgroundSemanticsDebug {
    std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];

    if (_semanticDebugEnabled) {
        if (!_semanticDebugModifierAdded) {
            _semanticDebugModifier = VROShaderFactory::createSemanticDebugModifier();

            __weak VROViewAR *weakSelf = self;
            _semanticDebugModifier->setUniformBinder("ar_viewport_size", VROShaderProperty::Vec3,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    VROViewAR *strongSelf = weakSelf;
                    if (strongSelf) {
                        VROVector3f size((float)strongSelf->_currentViewport.getWidth(),
                                        (float)strongSelf->_currentViewport.getHeight(), 0.0f);
                        uniform->setVec3(size);
                    }
                });

            _semanticDebugModifier->setUniformBinder("ar_semantic_texture_transform", VROShaderProperty::Mat4,
                [weakSelf](VROUniform *uniform, const VROGeometry *geometry, const VROMaterial *material) {
                    VROViewAR *strongSelf = weakSelf;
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

- (void)setSemanticDebugEnabled:(BOOL)enabled {
    _semanticDebugEnabled = enabled;
    // The modifier is added/removed in updateBackgroundSemanticsDebug on the next frame.
}

- (void)initARSessionWithViewport:(VROViewport)viewport scene:(std::shared_ptr<VROScene>)scene {
    _cameraBackground = VROSurface::createSurface(viewport.getX() + viewport.getWidth()  / 2.0,
                                                  viewport.getY() + viewport.getHeight() / 2.0,
                                                  viewport.getWidth(), viewport.getHeight(),
                                                  0, 0, 1, 1);
    _cameraBackground->setScreenSpace(true);
    _cameraBackground->setName("Camera");

    std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];
    material->setLightingModel(VROLightingModel::Constant);
    material->getDiffuse().setTexture(_arSession->getCameraBackgroundTexture());
    material->setWritesToDepthBuffer(false);
    material->setNeedsToneMapping(false);
    material->setCullMode(VROCullMode::None); // Required for mirrored mode when using front-facing camera

    // NOTE: We do NOT add the occlusion modifier here because we don't have the depth texture yet.
    // The modifier will be added in updateBackgroundOcclusionWithFrame when depth data is available.
    // This ensures the ao_map uniform is properly declared in the shader.

    _arSession->setViewport(viewport);
    _arSession->run();
}

- (void)setRenderedFrameViewPort:(VROViewport)viewport{
    _viewport = viewport;
    [self.viewRecorder setRecorderWidth:viewport.getWidth() height:viewport.getHeight()];
}

+ (BOOL) isARSupported {
  if (@available(iOS 11, *)) {
    return [ARConfiguration isSupported];
  }
  return false;
}

- (void)recenterTracking {
    // TODO Implement this, try to share code with VROSceneRendererCardboardOpenGL; maybe
    //      move the functionality into VRORenderer
}

- (void)setDepthDebugEnabled:(BOOL)enabled opacity:(float)opacity {
    _depthDebugEnabled = enabled;
    _depthDebugOpacity = opacity;

    // The uniform binder will dynamically read _depthDebugEnabled and _depthDebugOpacity,
    // so changes take effect on the next frame automatically.
    //
    // When disabled, the uniform binder sets opacity to 0, making the debug overlay invisible.
    // If depth features are completely disabled (no occlusion and no debug), the modifiers
    // will be removed in updateBackgroundOcclusionWithFrame on the next frame.
}

#pragma mark - Monocular Depth Estimation

- (void)setMonocularDepthEnabled:(BOOL)enabled {
    if (self.trackingType == VROTrackingType::DOF6) {
        std::shared_ptr<VROARSessioniOS> sessioniOS =
            std::dynamic_pointer_cast<VROARSessioniOS>(_arSession);
        if (sessioniOS) {
            sessioniOS->setMonocularDepthEnabled(enabled);
        }
    }
}

- (BOOL)isMonocularDepthSupported {
    if (self.trackingType == VROTrackingType::DOF6) {
        std::shared_ptr<VROARSessioniOS> sessioniOS =
            std::dynamic_pointer_cast<VROARSessioniOS>(_arSession);
        if (sessioniOS) {
            return sessioniOS->isMonocularDepthSupported();
        }
    }
    return NO;
}

- (BOOL)isMonocularDepthModelAvailable {
    // Check framework bundle first (model bundled in ViroKit)
    NSBundle *frameworkBundle = [NSBundle bundleForClass:[VROViewAR class]];
    NSString *bundledPath = [frameworkBundle pathForResource:@"DepthPro" ofType:@"mlmodelc"];
    
    // Fallback to main app bundle (for custom deployments)
    if (!bundledPath) {
        bundledPath = [[NSBundle mainBundle] pathForResource:@"DepthPro" ofType:@"mlmodelc"];
    }
    
    return bundledPath != nil;
}

- (void)setPreferMonocularDepth:(BOOL)prefer {
    if (self.trackingType == VROTrackingType::DOF6) {
        std::shared_ptr<VROARSessioniOS> session = std::dynamic_pointer_cast<VROARSessioniOS>([self getARSession]);
        if (session) {
            session->setPreferMonocularDepth(prefer);
        }
    }
}

- (BOOL)isPreferMonocularDepth {
    if (self.trackingType == VROTrackingType::DOF6) {
        std::shared_ptr<VROARSessioniOS> session = std::dynamic_pointer_cast<VROARSessioniOS>([self getARSession]);
        if (session) {
            return session->isPreferMonocularDepth();
        }
    }
    return NO;
}

- (void)setMonocularDepthScale:(float)scale {
    if (self.trackingType == VROTrackingType::DOF6) {
        std::shared_ptr<VROARSessioniOS> session = std::dynamic_pointer_cast<VROARSessioniOS>([self getARSession]);
        if (session) {
            session->setMonocularDepthScale(scale);
        }
    }
}

- (void)setMonocularDepthTargetFPS:(int)fps {
    if (self.trackingType == VROTrackingType::DOF6) {
        std::shared_ptr<VROARSessioniOS> session = std::dynamic_pointer_cast<VROARSessioniOS>([self getARSession]);
        if (session) {
            session->setMonocularDepthTargetFPS(fps);
        }
    }
}

- (void)setFrontCameraEnabled:(BOOL)enabled {
    std::shared_ptr<VROARSessioniOS> session = std::dynamic_pointer_cast<VROARSessioniOS>([self getARSession]);
    if (!session) return;

    session->setFrontCameraEnabled(enabled); // also calls updateTrackingType internally
    [self runChangedConfiguration:session];
}

- (void)setBodyTrackingEnabled:(BOOL)enabled {
    std::shared_ptr<VROARSessioniOS> session = std::dynamic_pointer_cast<VROARSessioniOS>([self getARSession]);
    if (!session) return;

    session->setBodyTrackingEnabled(enabled); // also calls updateTrackingType internally
    [self runChangedConfiguration:session];
}

- (void)runChangedConfiguration:(std::shared_ptr<VROARSessioniOS>)session {
    // If session already running, hot-swap the config via ARKit directly.
    // ARKit supports calling runWithConfiguration: on a live session.
    // Do NOT call session->run() here — that recreates the delegate and
    // would race with an in-flight render frame.
    if (!session->isPaused()) {
        ARConfiguration *newConfig = session->getSessionConfiguration();
        if (newConfig) {
            ARSession *arSession = session->getARSession();
            [arSession runWithConfiguration:newConfig
                                    options:ARSessionRunOptionResetTracking];
        }
    }
    // If paused/not yet started, the next run() call from normal init flow
    // will use the already-updated _sessionConfiguration.
}

@end

@implementation VROGlassView

- (id)initWithFrame:(CGRect)frame delegate:(NSObject<VRODebugDrawDelegate> *)delegate {
    self = [super initWithFrame:frame];
    if (self) {
        _debugDrawDelegate = delegate;
        self.backgroundColor = [UIColor clearColor];
    }
    return self;
}

- (void)drawRect:(CGRect)rect {
    if (self.debugDrawDelegate) {
        [self.debugDrawDelegate drawRect];
    }
}

@end
