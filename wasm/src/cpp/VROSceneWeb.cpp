//
//  VROSceneWeb.cpp
//  ViroRenderer — Web (WASM) library entry point
//
//  See VROSceneWeb.h. Render loop mirrors VROViewScene::drawFrame; the scene
//  build mirrors VROBoxTest but with no texture (so no image/SDL load at
//  scene-build time) and minimal lighting (Blinn), so we exercise the least
//  amount of the renderer needed to prove the pipeline.
//

#include "VROSceneWeb.h"

#include <algorithm>
#include <emscripten/bind.h>
#include <emscripten/em_js.h>
#include <algorithm>
#include <cmath>
#include <functional>

#include "VROLog.h"
#include "VRORenderer.h"
#include "VRORendererConfiguration.h"
#include "VRODriverOpenGLWasm.h"
#include "VROInputControllerWasm.h"
#include "VROInputControllerBase.h"
#include "VROInputType.h"
#include "VROThreadRestricted.h"
#include "VROEye.h"
#include "VROPlatformUtil.h"

#include "VROSceneController.h"
#include "VROScene.h"
#include "VROImageUtil.h"
#include "VROARPointCloud.h"
#include "VROFixedParticleEmitter.h"
#include "VROPortal.h"
#include "VROPortalFrame.h"
#include "VRONode.h"
#include "VRONodeCamera.h"
#include "VROLight.h"
#include "VROBox.h"
#include "VROSphere.h"
#include "VROSurface.h"
#include "VROText.h"
#include "VROTypeface.h"
#include "VROTypefaceWasm.h"
#include "VROPolyline.h"
#include "VROPolygon.h"
#include "VROGeometry.h"
#include "VROGeometrySource.h"
#include "VROGeometryElement.h"
#include "VROParticleEmitter.h"
#include "VROParticleModifier.h"
#include "VROBillboardConstraint.h"
#include "VROPhysicsWorld.h"
#include "VROPhysicsBody.h"
#include "VROPhysicsShape.h"
#include "VROPhysicsBodyDelegate.h"
#include "VROMaterial.h"
#include "VROMaterialVisual.h"
#include "VROShaderModifier.h"
#include "VROTexture.h"
#include "VROTextureSubstrateOpenGL.h"
#include "VROData.h"
#include "VROTransaction.h"
#include "VROEventDelegate.h"
#include "VROGLTFLoader.h"
#include "VROFBXLoader.h"
#include "VROOBJLoader.h"
#include "VROHDRLoader.h"
#include "VROModelIOUtil.h"
#include "VROExecutableAnimation.h"
#include "VROTimingFunction.h"
#include "VROARWeb.h"
#include "VROQuaternion.h"
#include "VROMorpher.h"
#include "VROStringUtil.h"
#include "VROPostProcessEffectFactory.h"
#include <set>

#include <unordered_map>
#include <vector>
#include <sstream>

/**
 The face every text geometry on web is rendered in.

 Roboto, and Apache 2.0, because these fonts are baked into the wasm data blob
 and ship with it — a face we are not licensed to redistribute cannot be in
 there. It is also what Android and Quest use, so the web player now agrees with
 them rather than being a third typeface.
 */
static const std::string kWebSystemFont = "Roboto";

static VROSceneWeb *sInstance = nullptr;

// Minimal click handler for the demo cube: toggles the diffuse color on each
// click so touch → hit-test → click wiring is visible without any component API.
class CubeClickDelegate : public VROEventDelegate {
public:
    CubeClickDelegate(std::shared_ptr<VROMaterial> material) : _material(material), _toggled(false) {}
    virtual ~CubeClickDelegate() {}

    virtual void onClick(int source, std::shared_ptr<VRONode> node,
                         ClickState clickState, std::vector<float> position) {
        if (clickState != ClickState::ClickUp) {
            return;
        }
        std::shared_ptr<VROMaterial> material = _material.lock();
        if (!material) {
            return;
        }
        _toggled = !_toggled;
        if (_toggled) {
            material->getDiffuse().setColor({1.0, 0.4, 0.2, 1.0});
        } else {
            material->getDiffuse().setColor({0.2, 0.6, 1.0, 1.0});
        }
        pinfo("VROSceneWeb: cube clicked, toggled color");
    }

private:
    std::weak_ptr<VROMaterial> _material;
    bool _toggled;
};

// The shortest time between two drawn frames, in ms; 0 draws on every display
// frame. Set by viroSetMaxFrameRate.
static double sMinFrameInterval = 0;
static double sNextFrameTime = 0;

// emscripten_set_main_loop requires a plain C-style callback.
static void VROSceneWebMainLoop() {
    if (sInstance == nullptr) return;
    if (sMinFrameInterval > 0) {
        // Display frames arrive a little early or late, so one within a few ms
        // of its slot is drawn. Slots advance by the interval, not from the time
        // drawn, or a cap that does not divide the display rate would round down
        // to one that does (24 fps for 30 on a 72 Hz display).
        double now = emscripten_get_now();
        if (now < sNextFrameTime - 4) return;
        sNextFrameTime = now - sNextFrameTime > sMinFrameInterval ? now + sMinFrameInterval
                                                                   : sNextFrameTime + sMinFrameInterval;
    }
    sInstance->drawFrame();
}

VROSceneWeb::VROSceneWeb(std::string canvasSelector, int width, int height) :
    _frame(0),
    _width(width),
    _height(height),
    _angle(0),
    _canvasSelector(canvasSelector) {

    sInstance = this;
    VROThreadRestricted::setThread(VROThreadName::Renderer);

    pinfo("Constructing VROSceneWeb on canvas [%s] (%d x %d)",
          canvasSelector.c_str(), width, height);

    EmscriptenWebGLContextAttributes attribs;
    emscripten_webgl_init_context_attributes(&attribs);
    attribs.majorVersion = 2;
    attribs.minorVersion = 0;
    attribs.explicitSwapControl = 0;
    attribs.depth = 1;
    attribs.stencil = 1;
    attribs.antialias = 1;
    // Opaque, as a native view is: a see-through canvas showed the page behind
    // empty space.
    attribs.alpha = 0;

    _context = emscripten_webgl_create_context(_canvasSelector.c_str(), &attribs);
    if (_context <= 0) {
        pabort("Failed to create WebGL2 context for canvas [%s]", _canvasSelector.c_str());
        return;
    }
    emscripten_webgl_make_context_current(_context);

    // WebGL2 needs EXT_color_buffer_float enabled before rendering to float
    // (RGBA16F/RG16F) targets, which HDR/bloom/PBR-IBL use. Enable it and record
    // support so the driver can degrade gracefully when it's unavailable.
    bool colorBufferFloat = emscripten_webgl_enable_extension(_context, "EXT_color_buffer_float");
    pinfo("EXT_color_buffer_float supported: %d", colorBufferFloat);

    _driver = std::make_shared<VRODriverOpenGLWasm>();
    _driver->setColorBufferFloatSupported(colorBufferFloat);
    _inputController = std::make_shared<VROInputControllerWasm>(_driver);

    // Request the full effect set. VROChoreographer auto-degrades each effect
    // based on driver capability (getColorRenderingMode / isBloomSupported),
    // which we've wired to EXT_color_buffer_float above — so on a GPU/browser
    // without float color buffers these fall back to the non-HDR pipeline.
    VRORendererConfiguration config;
    config.enableShadows = true;
    config.enableBloom = true;
    config.enableHDR = true;
    config.enablePBR = true;

    _renderer = std::make_shared<VRORenderer>(
        config, std::dynamic_pointer_cast<VROInputControllerBase>(_inputController));

    buildEmptyScene();
    emscripten_set_main_loop(VROSceneWebMainLoop, 0, 0);
}

VROSceneWeb::~VROSceneWeb() {
    // The constructor started the global emscripten main loop and created the
    // WebGL context; both are process-global and outlive this object unless
    // released here. Without the cancel, destroying a scene leaves the loop
    // firing drawFrame() forever (the sInstance guard only stops the draw, not
    // the rAF churn), and a re-init would stack a second loop on top.
    if (sInstance == this) {
        sInstance = nullptr;
    }
    emscripten_cancel_main_loop();
    if (_context > 0) {
        emscripten_webgl_destroy_context(_context);
        _context = 0;
    }
}

std::shared_ptr<VROPortal> VROSceneWeb::getRootNode() {
    if (!_scene) {
        return nullptr;
    }
    return _scene->getRootNode();
}

void VROSceneWeb::setActiveCameraNode(std::shared_ptr<VRONode> node) {
    if (_renderer && node) {
        _renderer->setPointOfView(node);
    }
}

std::shared_ptr<VRODriverOpenGLWasm> VROSceneWeb::getDriver() {
    return _driver;
}

std::shared_ptr<VRORenderer> VROSceneWeb::getRenderer() {
    return _renderer;
}

std::shared_ptr<VROScene> VROSceneWeb::getScene() {
    return _scene;
}

void VROSceneWeb::buildEmptyScene() {
    _sceneController = std::make_shared<VROSceneController>();
    _scene = _sceneController->getScene();
    std::shared_ptr<VROPortal> rootNode = _scene->getRootNode();
    rootNode->setPosition({0, 0, 0});

    // No default lights: the bridge provides lights explicitly (parity with the
    // native SDK, where scenes need lights unless using Constant lighting). A
    // default camera is kept so scenes render before defining a ViroCamera.
    std::shared_ptr<VRONodeCamera> camera = std::make_shared<VRONodeCamera>();
    _cameraNode = std::make_shared<VRONode>();
    _cameraNode->setCamera(camera);
    rootNode->addChildNode(_cameraNode);

    _renderer->setSceneController(_sceneController, _driver);
    _renderer->setPointOfView(_cameraNode);
}

void VROSceneWeb::initAR() {
    _arSession = std::make_shared<VROARSessionWeb>();
    _arSession->run();
    _hasARPose = false;
    _lastARRotation = VROMatrix4f::identity();
}

void VROSceneWeb::setFloorVisible(bool visible) {
    if (_floorNode) {
        _floorNode->setPosition({0, visible ? -2.0f : -1000.0f, -5});
    }
}

std::shared_ptr<VROARSessionWeb> VROSceneWeb::getARSession() {
    return _arSession;
}

void VROSceneWeb::buildCubeScene() {
    // Reuse the empty scene's root/camera, then add demo geometry and lights.
    // buildEmptyScene intentionally creates no lights (bridge parity), so a
    // Blinn/Lambert demo must supply its own or it renders black. Three-point
    // setup mirrors feat-web-platform's 6c9d3eb9: bright enough that faces
    // crossing the material's bloom threshold also exercise the bloom pass.
    std::shared_ptr<VROPortal> rootNode = getRootNode();
    if (!rootNode) {
        return;
    }

    std::shared_ptr<VROLight> ambient = std::make_shared<VROLight>(VROLightType::Ambient);
    ambient->setColor({1.0f, 1.0f, 1.0f});
    ambient->setIntensity(350);
    rootNode->addLight(ambient);

    std::shared_ptr<VROLight> key = std::make_shared<VROLight>(VROLightType::Directional);
    key->setColor({1.0f, 1.0f, 1.0f});
    key->setIntensity(1000);
    key->setDirection({-0.4f, -1.0f, -0.6f}); // above-front-left key
    key->setCastsShadow(true);
    rootNode->addLight(key);

    std::shared_ptr<VROLight> fill = std::make_shared<VROLight>(VROLightType::Omni);
    fill->setColor({0.6f, 0.75f, 1.0f});
    fill->setIntensity(600);
    fill->setPosition({3.0f, 1.0f, -2.0f}); // cool rim from the right
    rootNode->addLight(fill);

    std::shared_ptr<VROBox> box = VROBox::createBox(2, 2, 2);
    box->setName("Cube");

    std::shared_ptr<VROMaterial> material = box->getMaterials()[0];
    material->setLightingModel(VROLightingModel::Blinn);
    material->getDiffuse().setColor({0.2, 0.6, 1.0, 1.0});
    // Emit bloom on the brightly-lit faces so the bloom pass is visibly validated.
    material->setBloomThreshold(0.6);

    _boxNode = std::make_shared<VRONode>();
    _boxNode->setGeometry(box);
    _boxNode->setPosition({0, 0, -5});
    rootNode->addChildNode(_boxNode);

    // A floor to receive the cube's shadow (validates the shadow pass visually).
    std::shared_ptr<VROSurface> floor = VROSurface::createSurface(20, 20);
    std::shared_ptr<VROMaterial> floorMaterial = floor->getMaterials()[0];
    floorMaterial->setLightingModel(VROLightingModel::Lambert);
    floorMaterial->getDiffuse().setColor({0.5, 0.5, 0.5, 1.0});

    _floorNode = std::make_shared<VRONode>();
    _floorNode->setGeometry(floor);
    _floorNode->setPosition({0, -2, -5});
    _floorNode->setRotationEuler({-(float) M_PI_2, 0, 0});
    rootNode->addChildNode(_floorNode);

    // Make the cube tappable: toggle its color on click (demo feedback).
    _cubeDelegate = std::make_shared<CubeClickDelegate>(material);
    _cubeDelegate->setEnabledEvent(VROEventDelegate::EventAction::OnClick, true);
    _boxNode->setEventDelegate(_cubeDelegate);
}

void VROSceneWeb::drawFrame() {
    emscripten_webgl_make_context_current(_context);

    VROViewport viewport(0, 0, _width, _height);
    if (viewport.getWidth() == 0 || viewport.getHeight() == 0) {
        return;
    }

    // AR mode: drive the camera from the injected pose (slam-wasm) and draw the
    // camera background. Mirrors the native ARCore render loop.
    if (_arSession) {
        drawFrameAR(viewport);
        _frame++;
        return;
    }

    // Demo-only: spin the cube if buildCubeScene created one. Bridge-built
    // scenes animate via the C API / their own logic instead.
    if (_boxNode) {
        _angle += 0.01f;
        _boxNode->setRotationEuler({0, _angle, 0});
    }

    VROFieldOfView fov = _renderer->computeUserFieldOfView(viewport.getWidth(), viewport.getHeight());
    VROMatrix4f projection = _renderer->computeProjection(viewport.getWidth(), viewport.getHeight(),
                                                         kZNear, _renderer->getFarClippingPlane());

    // Give the input controller the same view/projection/viewport used to render
    // this frame, so screen touches unproject into matching world rays.
    _inputController->setRenderState(_renderer->getLookAtMatrix(), projection, _width, _height);

    _renderer->setClearColor({0.1, 0.1, 0.12, 1.0}, _driver);

    _renderer->prepareFrame(_frame, viewport, fov, VROMatrix4f::identity(), projection, _driver);
    glViewport(viewport.getX(), viewport.getY(), viewport.getWidth(), viewport.getHeight());
    _renderer->renderEye(VROEyeType::Monocular, _renderer->getLookAtMatrix(), projection, viewport, _driver);
    _renderer->renderHUD(VROEyeType::Monocular, VROMatrix4f::identity(), projection, _driver);
    _renderer->endFrame(_driver);

    _frame++;
}

void VROSceneWeb::drawFrameAR(VROViewport viewport) {
    _arSession->setViewport(viewport);
    std::unique_ptr<VROARFrame> &frame = _arSession->updateFrame();
    const std::shared_ptr<VROARCamera> camera = frame->getCamera();

    // Draw the live camera feed behind the scene. Like the native ARCore path,
    // this is a screen-space VROSurface whose diffuse is the JS-uploaded camera
    // texture; created lazily and sized to the viewport.
    std::shared_ptr<VROTexture> cameraTexture = _arSession->getCameraBackgroundTexture();
    if (cameraTexture) {
        if (!_cameraBackground) {
            _cameraBackground = VROSurface::createSurface(
                viewport.getX() + viewport.getWidth() / 2.0f,
                viewport.getY() + viewport.getHeight() / 2.0f,
                viewport.getWidth(), viewport.getHeight(), 0, 0, 1, 1);
            _cameraBackground->setScreenSpace(true);
            _cameraBackground->setName("Camera");

            std::shared_ptr<VROMaterial> material = _cameraBackground->getMaterials()[0];
            material->setLightingModel(VROLightingModel::Constant);
            material->setWritesToDepthBuffer(false);
            material->setNeedsToneMapping(false);
        }
        // Follow the viewport (the URL bar and rotation both resize it) and crop
        // the image to fill it, matching the projection; see getView.
        VROARCameraWeb::View view = _arSession->getWebCamera()->getView(viewport);
        float bg[6] = {(float) viewport.getX(), (float) viewport.getY(),
                       (float) viewport.getWidth(), (float) viewport.getHeight(),
                       view.trimU, view.trimV};
        if (!std::equal(bg, bg + 6, _cameraBackgroundLayout)) {
            std::copy(bg, bg + 6, _cameraBackgroundLayout);
            _cameraBackground->setX(bg[0] + bg[2] / 2.0f);
            _cameraBackground->setY(bg[1] + bg[3] / 2.0f);
            _cameraBackground->setWidth(bg[2]);
            _cameraBackground->setHeight(bg[3]);
            _cameraBackground->setU0(view.trimU);
            _cameraBackground->setU1(1 - view.trimU);
            _cameraBackground->setV0(view.trimV);
            _cameraBackground->setV1(1 - view.trimV);
        }
        _cameraBackground->getMaterials()[0]->getDiffuse().setTexture(cameraTexture);
        // A byte-uploaded (viroCreateTextureRGBA) feed is a fresh VROTexture each
        // frame; force its GPU upload now so the background samples real pixels
        // this frame (otherwise the one-shot texture is replaced before it
        // hydrates, sampling empty → blank feed). A source texture is already on
        // the GPU, and this is a no-op for it.
        cameraTexture->prewarm(_driver);
        _renderer->setCameraBackgroundTexture(cameraTexture);
        if (!_scene->getRootNode()->getBackground()) {
            _scene->getRootNode()->setBackground(_cameraBackground);
        }
    }


    // Always render so the live camera feed is visible even before tracking
    // converges (mirrors native ARCore, which shows the camera while waiting).
    // Until the first Normal pose the scene renders at the default point of view.
    // After it, a dropout never goes back there: Limited means the rotation is
    // still sound (the tracker keeps it from the gyro) and only the position is
    // held; Unavailable holds both. Resetting to identity on every such frame
    // swung the content to a default pose and back through each dropout burst.
    VROFieldOfView fov;
    VROMatrix4f projection = camera->getProjection(viewport, kZNear,
                                                   _renderer->getFarClippingPlane(), &fov);
    VROARTrackingState trackingState = camera->getTrackingState();
    if (trackingState == VROARTrackingState::Normal) {
        _lastARRotation = camera->getRotation();
        _cameraNode->getCamera()->setPosition(camera->getPosition());
        _hasARPose = true;
    } else if (trackingState == VROARTrackingState::Limited && _hasARPose) {
        _lastARRotation = camera->getRotation();
    }
    VROMatrix4f rotation = _hasARPose ? _lastARRotation : VROMatrix4f::identity();

    _inputController->setRenderState(_renderer->getLookAtMatrix(), projection, _width, _height);

    updatePointCloud(frame);

    _renderer->prepareFrame(_frame, viewport, fov, rotation, projection, _driver);
    glViewport(viewport.getX(), viewport.getY(), viewport.getWidth(), viewport.getHeight());
    _renderer->renderEye(VROEyeType::Monocular, _renderer->getLookAtMatrix(), projection, viewport, _driver);
    _renderer->renderHUD(VROEyeType::Monocular, VROMatrix4f::identity(), projection, _driver);
    _renderer->endFrame(_driver);
}

void VROSceneWeb::setPointCloudDisplay(bool display, std::shared_ptr<VROTexture> surfaceTexture,
                                       VROVector3f scale, int maxPoints) {
    _displayPointCloud = display;
    if (!display) {
        if (_pointCloudNode) _pointCloudNode->removeFromParentNode();
        if (_pointCloudEmitter) _pointCloudEmitter->forceClearParticles();
        return;
    }
    if (!_pointCloudEmitter) {
        _pointCloudEmitter = std::make_shared<VROFixedParticleEmitter>(_driver);
        _pointCloudNode = std::make_shared<VRONode>();
        _pointCloudNode->setName("PointCloud");
        _pointCloudNode->setParticleEmitter(_pointCloudEmitter);
    }
    _pointCloudEmitter->setMaxParticles(maxPoints > 0 ? maxPoints : 500);
    _pointCloudEmitter->setParticleScale(scale);

    // The same surface VROARScene gives its emitter: a quad, additive, no bloom.
    std::shared_ptr<VROSurface> surface = VROSurface::createSurface(1, 1);
    std::shared_ptr<VROMaterial> material = surface->getMaterials()[0];
    material->getDiffuse().setTexture(surfaceTexture ? surfaceTexture : getPointCloudTexture());
    material->setBloomThreshold(-1);
    material->setBlendMode(VROBlendMode::Add);
    _pointCloudEmitter->setParticleSurface(surface);
}

void VROSceneWeb::updatePointCloud(const std::unique_ptr<VROARFrame> &frame) {
    if (!_displayPointCloud || !_pointCloudEmitter || !frame || !_scene) return;
    // The bridge swaps the root when it navigates; follow it.
    std::shared_ptr<VROPortal> root = _scene->getRootNode();
    if (root && _pointCloudNode->getParentNode() != root) {
        _pointCloudNode->removeFromParentNode();
        root->addChildNode(_pointCloudNode);
    }
    _pointCloudEmitter->setParticleTransforms(frame->getPointCloud()->getPoints());
}

void VROSceneWeb::setSize(int width, int height) {
    _width = width;
    _height = height;
}

void VROSceneWeb::onTouch(int action, float x, float y) {
    if (_inputController) {
        _inputController->onScreenTouch(action, x, y);
    }
}

void VROSceneWeb::onPinch(float scaleFactor, int state) {
    if (!_inputController || state < (int) VROEventDelegate::PinchState::PinchStart ||
        state > (int) VROEventDelegate::PinchState::PinchEnd) {
        return;
    }
    // Qualified: VROInputControllerWasm::onPinch(state, scale, x, y) hides the
    // base overload.
    _inputController->VROInputControllerBase::onPinch(
        ViroCardBoard::InputSource::Controller,
        scaleFactor,
        static_cast<VROEventDelegate::PinchState>(state));
}

void VROSceneWeb::onScroll(float x, float y) {
    if (_inputController) {
        _inputController->onScroll(ViroCardBoard::InputSource::Controller, x, y);
    }
}

void VROSceneWeb::setReticleVisible(bool visible) {
    if (!_inputController) return;
    std::shared_ptr<VROInputPresenter> presenter = _inputController->getPresenter();
    if (!presenter) return;
    std::shared_ptr<VROReticle> reticle = presenter->getReticle();
    if (reticle) {
        reticle->setEnabled(visible);
    }
}

void VROSceneWeb::onPointerHover(bool active, float x, float y) {
    if (!_inputController) {
        return;
    }
    if (active) {
        _inputController->setPointerHover(x, y);
    } else {
        _inputController->clearPointerHover();
    }
}

void VROSceneWeb::onPinch(int state, float scale, float x, float y) {
    if (_inputController) {
        _inputController->onPinch(state, scale, x, y);
    }
}

void VROSceneWeb::onRotate(int state, float radians, float x, float y) {
    if (_inputController) {
        _inputController->onRotate(state, radians, x, y);
    }
}

#pragma mark - JS bindings

// A single global scene instance owned by the module. JS calls initViroScene()
// once the canvas exists, then the emscripten main loop drives drawFrame().
static std::shared_ptr<VROSceneWeb> sScene;

// Defined below the C API registries it clears; declared here so initViroScene
// can re-init cleanly.
static void destroyViroScene();

static void initViroScene(std::string canvasSelector, int width, int height) {
    // A second init must not stack another main loop on the first scene.
    if (sScene) {
        destroyViroScene();
    }
    sScene = std::make_shared<VROSceneWeb>(canvasSelector, width, height);
}

// --- Post-processing effects ---
//
// The renderer opens with all four on (VROSceneWeb's constructor asks for the
// full set and VROChoreographer degrades what the driver cannot do). The native
// scene navigators expose the same four as props and Studio switches HDR and
// bloom off, because Hable tone mapping renders pure white at about 0.77 and
// bright materials glow — neither of which the editor previews. Without these
// the web player was the only surface of the three still applying them.
//
// Each returns whether the effect is on after the call: asking for HDR on a
// driver without float colour buffers leaves it off, and the caller should know
// rather than assume.
static bool viroSetHDREnabled(bool enabled) {
    if (!sScene) return false;
    auto renderer = sScene->getRenderer();
    return renderer ? renderer->setHDREnabled(enabled) : false;
}
static bool viroSetBloomEnabled(bool enabled) {
    if (!sScene) return false;
    auto renderer = sScene->getRenderer();
    return renderer ? renderer->setBloomEnabled(enabled) : false;
}
static bool viroSetPBREnabled(bool enabled) {
    if (!sScene) return false;
    auto renderer = sScene->getRenderer();
    return renderer ? renderer->setPBREnabled(enabled) : false;
}
static bool viroSetShadowsEnabled(bool enabled) {
    if (!sScene) return false;
    auto renderer = sScene->getRenderer();
    return renderer ? renderer->setShadowsEnabled(enabled) : false;
}

// What this binary is: the virocore commit it was built from, whether that tree
// was dirty, and when. Compiled in (see CMakeLists) because by the time a report
// arrives the .wasm has been copied twice and carries no provenance otherwise.
#ifndef VIRO_WEB_BUILD_ID
#define VIRO_WEB_BUILD_ID "unknown"
#endif
static std::string viroGetBuildId() {
    return VIRO_WEB_BUILD_ID;
}

// The tone curve, separately from HDR. Studio switches this off and leaves HDR
// on, because isPBREnabled() is `_hdrEnabled && _pbrEnabled`: turning HDR off to
// lose the curve takes the whole PBR branch of VROShaderFactory with it, and a
// glTF material then falls back to Blinn — roughness, metalness and the AO map
// read by nothing, and the default specular washing the model out to white.
// Native has said this with ViroScene's `toneMappingEnabled` since the editor
// shipped; this is the same switch.
static void viroSetToneMappingEnabled(bool enabled) {
    if (!sScene) return;
    std::shared_ptr<VROScene> scene = sScene->getScene();
    if (!scene) return;
    scene->setToneMappingEnabled(enabled);
}

// ViroScene's postProcessEffects, in order. They run only on the HDR path, as on
// native. Returns how many names the engine knows (unknown ones are skipped), or
// -1 with no scene.
static int viroSetPostProcessEffects(emscripten::val names) {
    if (!sScene) return -1;
    std::shared_ptr<VROScene> scene = sScene->getScene();
    if (!scene) return -1;
    std::vector<std::string> effects = emscripten::vecFromJSArray<std::string>(names);
    scene->setPostProcessingEffects(effects);
    int known = 0;
    for (const std::string &effect : effects) {
        if (VROPostProcessEffectFactory::getEffectForString(effect) != VROPostProcessEffect::None) {
            known++;
        }
    }
    return known;
}

static void setViroSceneSize(int width, int height) {
    if (sScene) {
        sScene->setSize(width, height);
    }
}

// Draw at most `fps` frames a second; 0 or less draws on every display frame.
// A skipped display frame keeps the previous picture on the canvas.
static void viroSetMaxFrameRate(float fps) {
    sMinFrameInterval = fps > 0 ? 1000.0 / fps : 0;
}

// Stops drawing for good: a disposed renderer, or one whose WebGL context was
// lost, would otherwise keep running beside the renderer that replaces it.
static void viroStopMainLoop() {
    emscripten_cancel_main_loop();
}

static void viroOnTouch(int action, float x, float y) {
    if (sScene) {
        sScene->onTouch(action, x, y);
    }
}
// A mouse with no button held, or (active false) leaving the canvas.
static void viroOnPointerHover(bool active, float x, float y) {
    if (sScene) {
        sScene->onPointerHover(active, x, y);
    }
}
static void viroOnPinch(int state, float scale, float x, float y) {
    if (sScene) {
        sScene->onPinch(state, scale, x, y);
    }
}
static void viroOnRotate(int state, float radians, float x, float y) {
    if (sScene) {
        sScene->onRotate(state, radians, x, y);
    }
}

static void viroOnPinch(float scaleFactor, int state) {
    if (sScene) {
        sScene->onPinch(scaleFactor, state);
    }
}

static void viroOnScroll(float x, float y) {
    if (sScene) {
        sScene->onScroll(x, y);
    }
}

static void viroSetReticleVisible(bool visible) {
    if (sScene) {
        sScene->setReticleVisible(visible);
    }
}

static void viroBuildDemoCube() {
    if (sScene) {
        sScene->buildCubeScene();
    }
}

#pragma mark - Web C API (handle-based scene graph)

// The bridge (TS reconciler) builds the scene by calling these functions with
// opaque integer handles instead of pointers. Handles index into per-type
// tables of shared_ptrs held here; JS never sees a raw pointer or shared_ptr.
// Single-threaded (wasm main loop), so no locking is needed — the C API is
// invoked from JS callbacks between frames on the same thread as drawFrame.

static std::unordered_map<int, std::shared_ptr<VRONode>> sNodes;
static std::unordered_map<int, std::shared_ptr<VROGeometry>> sGeometries;
static std::unordered_map<int, std::shared_ptr<VROMaterial>> sMaterials;
// Pre-override materials per node, dropped with the node. Declared up here
// because viroDestroyNode erases it; see "Shader overrides" for what it holds.
static std::unordered_map<int,
    std::unordered_map<VROGeometry *, std::vector<std::shared_ptr<VROMaterial>>>>
    sShaderOverrideBaselines;
// The material each node was last given as a shader override.
static std::unordered_map<int, int> sShaderOverrideSources;
// Per node, the materials viroSetShaderOverrides merged in order, and per
// geometry the merged list it set, so a later call can tell a mesh still drawing
// the merge from one whose materials were replaced since.
static std::unordered_map<int, std::vector<int>> sShaderOverrideLayers;
static std::unordered_map<int,
    std::unordered_map<VROGeometry *, std::vector<std::shared_ptr<VROMaterial>>>>
    sShaderOverrideApplied;
// Per node, whether its overrides reach the whole subtree (a loaded model) or
// only the node's own geometry (a shape), as native does. Kept so the merges
// redone when a texture arrives keep the same reach.
static std::unordered_map<int, bool> sShaderOverrideRecursive;

// Per override material handle, the per-mesh copies applyShaderOverrideToNode
// made from it. A copy takes the override's uniform values once, when it is
// made, so the uniform setters forward later updates to each live copy. Weak,
// because a re-applied override replaces its copies and a destroyed node drops
// them.
static std::unordered_map<int, std::vector<std::weak_ptr<VROMaterial>>>
    sShaderOverrideCopies;

// Defined with the physics section below; viroDestroyNode needs it before that.
static void viroClearPhysicsBody(int nodeHandle);
static int sNextHandle = 1;
static int sRootHandle = 0;

// Per-node running animation, retained so it can be paused/resumed/stopped and
// re-executed for looping. (Declared here so viroDestroyNode can clear it.)
struct WebAnimState {
    std::shared_ptr<VROExecutableAnimation> anim;
    std::shared_ptr<VRONode> node;
    bool loop;
};
static std::unordered_map<int, std::shared_ptr<WebAnimState>> sNodeAnimations;

#pragma mark - Event marshaling (WASM -> JS)

// Single JS callback the bridge registers to receive node events. Signature:
//   cb(nodeHandle, eventAction, source, intArg, x, y, z, posCount)
// posCount is how many of x, y, z the event carried: a click on the background
// has no position, which the zeros alone cannot say. nodeHandle 0 is the
// ViroController delegate (node handles start at 1).
// eventAction matches VROEventDelegate::EventAction: 1=Hover, 2=Click,
// 7=Scroll, 8=Drag, 10=Pinch, plus Rotate and Fuse. intArg carries ClickState
// for clicks (1=down,2=up,3=clicked), isHovering (0/1), or the gesture state.
// For scroll, x/y are the deltas; for drag, x/y/z are the new world position;
// for pinch and rotate, x carries the scale or the radians.
static emscripten::val sEventCallback = emscripten::val::undefined();

// Per-node event delegate that forwards to sEventCallback tagged with the node's
// handle, so JS can route the event back to the right React component.
class VROWebEventDelegate : public VROEventDelegate {
public:
    VROWebEventDelegate(int handle) : _handle(handle) {}
    virtual ~VROWebEventDelegate() {}

    virtual void onClick(int source, std::shared_ptr<VRONode> node,
                         ClickState clickState, std::vector<float> position) {
        emit(EventAction::OnClick, source, (int) clickState, position);
    }
    virtual void onHover(int source, std::shared_ptr<VRONode> node,
                         bool isHovering, std::vector<float> position) {
        emit(EventAction::OnHover, source, isHovering ? 1 : 0, position);
    }
    virtual void onScroll(int source, std::shared_ptr<VRONode> node,
                          float x, float y) {
        emit(EventAction::OnScroll, source, 0, { x, y, 0.0f });
    }
    virtual void onDrag(int source, std::shared_ptr<VRONode> node,
                        VROVector3f newPosition) {
        emit(EventAction::OnDrag, source, 0,
             { newPosition.x, newPosition.y, newPosition.z });
    }
    // intArg is the gesture state; x carries the scale, or the radians.
    virtual void onPinch(int source, std::shared_ptr<VRONode> node,
                         float scaleFactor, PinchState pinchState) {
        emit(EventAction::OnPinch, source, (int) pinchState, {scaleFactor});
    }
    virtual void onRotate(int source, std::shared_ptr<VRONode> node,
                          float rotationRadians, RotateState rotateState) {
        emit(EventAction::OnRotate, source, (int) rotateState, {rotationRadians});
    }
    // Only a completed fuse, as the native bridges report it; the countdown
    // ratios above 0 are for a reticle, which the web does not draw.
    virtual void onFuse(int source, std::shared_ptr<VRONode> node, float timeToFuseRatio) {
        if (timeToFuseRatio > 0.0f) {
            return;
        }
        emit(EventAction::OnFuse, source, 0, {});
    }

private:
    void emit(int action, int source, int intArg, const std::vector<float> &pos) {
        if (sEventCallback.isUndefined() || sEventCallback.isNull()) {
            return;
        }
        float x = pos.size() > 0 ? pos[0] : 0.0f;
        float y = pos.size() > 1 ? pos[1] : 0.0f;
        float z = pos.size() > 2 ? pos[2] : 0.0f;
        sEventCallback(_handle, action, source, intArg, x, y, z, (int) pos.size());
    }
    int _handle;
};

static std::unordered_map<int, std::shared_ptr<VROWebEventDelegate>> sNodeDelegates;

static std::shared_ptr<VRONode> getNode(int h) {
    auto it = sNodes.find(h);
    return it == sNodes.end() ? nullptr : it->second;
}
static std::shared_ptr<VROGeometry> getGeometry(int h) {
    auto it = sGeometries.find(h);
    return it == sGeometries.end() ? nullptr : it->second;
}
static std::shared_ptr<VROMaterial> getMaterial(int h) {
    auto it = sMaterials.find(h);
    return it == sMaterials.end() ? nullptr : it->second;
}

// --- Nodes ---

static int viroCreateNode() {
    int h = sNextHandle++;
    sNodes[h] = std::make_shared<VRONode>();
    return h;
}

// Registers the active scene's root node and returns its (cached) handle.
static int viroGetRootNode() {
    if (sRootHandle != 0) {
        return sRootHandle;
    }
    if (!sScene) {
        return 0;
    }
    std::shared_ptr<VROPortal> root = sScene->getRootNode();
    if (!root) {
        return 0;
    }
    sRootHandle = sNextHandle++;
    sNodes[sRootHandle] = root;
    return sRootHandle;
}

static void viroSetNodePosition(int node, float x, float y, float z) {
    if (auto n = getNode(node)) n->setPosition({x, y, z});
}
static void viroSetNodeRotation(int node, float x, float y, float z) {
    if (auto n = getNode(node)) n->setRotationEuler({x, y, z});
}
static void viroSetNodeScale(int node, float x, float y, float z) {
    if (auto n = getNode(node)) n->setScale({x, y, z});
}
static void viroSetNodeOpacity(int node, float opacity) {
    if (auto n = getNode(node)) n->setOpacity(opacity);
}
static void viroSetNodeVisible(int node, bool visible) {
    if (auto n = getNode(node)) n->setHidden(!visible);
}
// A node that is not selectable is skipped by hit tests, along with its whole subtree.
static void viroSetNodeSelectable(int node, bool selectable) {
    if (auto n = getNode(node)) n->setSelectable(selectable);
}
// Pivots are node-local offsets, built the way VRTNode.mm does: a translation
// matrix the transform wraps rotation (or scale) in. (0,0,0) is the identity.
static void viroSetNodeRotationPivot(int node, float x, float y, float z) {
    if (auto n = getNode(node)) {
        VROMatrix4f pivot;
        pivot.translate(x, y, z);
        n->setRotationPivot(pivot);
    }
}
static void viroSetNodeScalePivot(int node, float x, float y, float z) {
    if (auto n = getNode(node)) {
        VROMatrix4f pivot;
        pivot.translate(x, y, z);
        n->setScalePivot(pivot);
    }
}
// Hit tests the node's triangles instead of its bounding box, for the whole subtree.
static void viroSetNodeHighAccuracyEvents(int node, bool enabled) {
    if (auto n = getNode(node)) n->setHighAccuracyEvents(enabled);
}
static void viroSetNodeGeometry(int node, int geometry) {
    auto n = getNode(node);
    auto g = getGeometry(geometry);
    if (n && g) n->setGeometry(g);
}
static void viroAddChildNode(int parent, int child) {
    auto p = getNode(parent);
    auto c = getNode(child);
    if (p && c) p->addChildNode(c);
}
static void viroRemoveNodeFromParent(int node) {
    if (auto n = getNode(node)) n->removeFromParentNode();
}
// --- Node rendering order, light masks, billboard and world position ---

// B3. Drawn-last wins among equal-depth fragments; the native nodes take the
// same int.
static void viroSetNodeRenderingOrder(int nodeHandle, int order) {
    if (auto n = getNode(nodeHandle)) n->setRenderingOrder(order);
}

// B4. The node half of light masking: a light lights a node only where their
// masks intersect. `recursive` matches VRONode's own parameter, which a loaded
// model needs — its geometry is on children, not on the handle the bridge owns.
static void viroSetNodeLightReceivingBitMask(int nodeHandle, int mask, bool recursive) {
    if (auto n = getNode(nodeHandle)) n->setLightReceivingBitMask(mask, recursive);
}
static void viroSetNodeShadowCastingBitMask(int nodeHandle, int mask, bool recursive) {
    if (auto n = getNode(nodeHandle)) n->setShadowCastingBitMask(mask, recursive);
}

// B2. Billboarding, as a constraint on the node — the same VROBillboardConstraint
// the native `transformBehaviors` prop installs. One per node: the map holds the
// live constraint so a change can remove the previous one rather than stacking a
// second that fights it.
static std::unordered_map<int, std::shared_ptr<VROBillboardConstraint>> sBillboards;

// axis: 0 = X, 1 = Y, 2 = Z, 3 = all; anything else removes the constraint.
static void viroSetNodeBillboard(int nodeHandle, int axis) {
    auto node = getNode(nodeHandle);
    if (!node) return;

    auto existing = sBillboards.find(nodeHandle);
    if (existing != sBillboards.end()) {
        node->removeConstraint(existing->second);
        sBillboards.erase(existing);
    }
    if (axis < 0 || axis > 3) {
        return;
    }

    VROBillboardAxis freeAxis;
    switch (axis) {
        case 0:  freeAxis = VROBillboardAxis::X; break;
        case 1:  freeAxis = VROBillboardAxis::Y; break;
        case 2:  freeAxis = VROBillboardAxis::Z; break;
        default: freeAxis = VROBillboardAxis::All; break;
    }
    auto constraint = std::make_shared<VROBillboardConstraint>(freeAxis);
    node->addConstraint(constraint);
    sBillboards[nodeHandle] = constraint;
}

// B7. A node's world position as [x, y, z].
//
// Anything measuring real distances needs this: inside a plane wrapper an
// asset's authored position is local to the plane, so the proximity runtime was
// comparing a camera world position against a plane-local one.
static emscripten::val viroGetNodeWorldPosition(int nodeHandle) {
    emscripten::val out = emscripten::val::array();
    auto node = getNode(nodeHandle);
    if (!node) return out;
    VROVector3f p = node->getWorldPosition();
    out.set(0, p.x);
    out.set(1, p.y);
    out.set(2, p.z);
    return out;
}

// What a ref's getTransformAsync reads on native: last frame's world transform,
// decomposed as VRTNodeModule does. [px,py,pz, rx,ry,rz (degrees), sx,sy,sz].
static emscripten::val viroGetNodeWorldTransform(int nodeHandle) {
    emscripten::val out = emscripten::val::array();
    auto node = getNode(nodeHandle);
    if (!node) return out;
    VROMatrix4f transform = node->getLastWorldTransform();
    VROVector3f position = transform.extractTranslation();
    VROVector3f scale = transform.extractScale();
    VROVector3f rotation = transform.extractRotation(scale).toEuler();
    float values[9] = { position.x, position.y, position.z,
                        toDegrees(rotation.x), toDegrees(rotation.y), toDegrees(rotation.z),
                        scale.x, scale.y, scale.z };
    for (int i = 0; i < 9; i++) out.set(i, values[i]);
    return out;
}
// The node's and its subtree's box, as getBoundingBoxAsync reads it on native.
// [minX, maxX, minY, maxY, minZ, maxZ].
static emscripten::val viroGetNodeBoundingBox(int nodeHandle) {
    emscripten::val out = emscripten::val::array();
    auto node = getNode(nodeHandle);
    if (!node) return out;
    VROBoundingBox box = node->getUmbrellaBoundingBox();
    float values[6] = { box.getMinX(), box.getMaxX(), box.getMinY(), box.getMaxY(), box.getMinZ(), box.getMaxZ() };
    for (int i = 0; i < 6; i++) out.set(i, values[i]);
    return out;
}

// Morph targets. A glTF or FBX model carries its blend shapes in the geometry
// virocore already loaded; nothing on web could name one or move it, so a face
// rig that animates on a phone sat at its rest pose in a browser.
//
// Both act on the node's whole subtree, as the native bridges do: a loaded model
// keeps its meshes on child nodes, so a target named on the root would otherwise
// reach nothing.
static void viroSetMorphTargetWeight(int nodeHandle, std::string target, float weight) {
    auto node = getNode(nodeHandle);
    if (!node) return;
    for (const std::shared_ptr<VROMorpher> &morpher : node->getMorphers(true)) {
        morpher->setWeightForTarget(target, weight);
    }
}

// The names this model's meshes morph by, sorted and deduplicated across them.
static emscripten::val viroGetMorphTargetKeys(int nodeHandle) {
    emscripten::val out = emscripten::val::array();
    auto node = getNode(nodeHandle);
    if (!node) return out;
    std::set<std::string> keys;
    for (const std::shared_ptr<VROMorpher> &morpher : node->getMorphers(true)) {
        std::set<std::string> morphKeys = morpher->getMorphTargetKeys();
        keys.insert(morphKeys.begin(), morphKeys.end());
    }
    int i = 0;
    for (const std::string &key : keys) {
        out.set(i++, key);
    }
    return out;
}

// "cpu", "gpu" or "hybrid", matching the strings the native bridges take.
// Returns whether every morpher accepted it: the GPU path needs vertex
// attributes a model may not have left, and virocore refuses rather than
// degrade silently.
static bool viroSetMorphMode(int nodeHandle, std::string mode) {
    auto node = getNode(nodeHandle);
    if (!node) return false;
    VROMorpher::ComputeLocation location = VROMorpher::ComputeLocation::CPU;
    if (VROStringUtil::strcmpinsensitive("gpu", mode)) {
        location = VROMorpher::ComputeLocation::GPU;
    } else if (VROStringUtil::strcmpinsensitive("hybrid", mode)) {
        location = VROMorpher::ComputeLocation::Hybrid;
    }
    bool ok = true;
    for (const std::shared_ptr<VROMorpher> &morpher : node->getMorphers(true)) {
        ok = morpher->setComputeLocation(location) && ok;
    }
    return ok;
}

static void viroErasePortalDelegate(int node);
static void viroDestroyNode(int node) {
    viroErasePortalDelegate(node);
    sNodes.erase(node);
    sNodeDelegates.erase(node);
    sNodeAnimations.erase(node);
    sShaderOverrideBaselines.erase(node);
    sShaderOverrideSources.erase(node);
    sShaderOverrideLayers.erase(node);
    sShaderOverrideApplied.erase(node);
    sShaderOverrideRecursive.erase(node);
    sBillboards.erase(node);
    viroClearPhysicsBody(node);
}

// --- Events ---

static void viroSetEventCallback(emscripten::val callback) {
    sEventCallback = callback;
}

static std::shared_ptr<VROWebEventDelegate> nodeDelegate(int node) {
    auto n = getNode(node);
    if (!n) return nullptr;
    auto it = sNodeDelegates.find(node);
    if (it != sNodeDelegates.end()) return it->second;
    auto delegate = std::make_shared<VROWebEventDelegate>(node);
    sNodeDelegates[node] = delegate;
    n->setEventDelegate(delegate);
    return delegate;
}

// eventAction: VROEventDelegate::EventAction (1=Hover, 2=Click, ...).
static void viroSetNodeEventEnabled(int node, int eventAction, bool enabled) {
    if (auto delegate = nodeDelegate(node)) {
        delegate->setEnabledEvent(static_cast<VROEventDelegate::EventAction>(eventAction), enabled);
    }
}
static void viroSetNodeTimeToFuse(int node, float millis) {
    if (auto delegate = nodeDelegate(node)) delegate->setTimeToFuse(millis);
}

// ViroController: a delegate on the input controller's presenter, which the
// controller hands every click, pinch, rotate and fuse, background hits included.
// The presenter holds it weakly, so this keeps it alive; setting it again on each
// call covers a renderer rebuilt after a lost context.
static std::shared_ptr<VROWebEventDelegate> sControllerDelegate;
static void viroSetControllerEventEnabled(int eventAction, bool enabled) {
    if (!sScene) return;
    std::shared_ptr<VROInputControllerWasm> input = sScene->getInputController();
    if (!input) return;
    std::shared_ptr<VROInputPresenter> presenter = input->getPresenter();
    if (!presenter) return;
    if (!sControllerDelegate) {
        sControllerDelegate = std::make_shared<VROWebEventDelegate>(0);
    }
    presenter->setEventDelegate(sControllerDelegate);
    sControllerDelegate->setEnabledEvent(static_cast<VROEventDelegate::EventAction>(eventAction), enabled);
}

// Configure the native Viro drag solver for a web node.
// dragType: 0=FixedDistance, 1=FixedDistanceOrigin, 2=FixedToPlane, 3=FixedToWorld.
static void viroSetNodeDragConfig(int nodeHandle, int dragType,
                                  float pointX, float pointY, float pointZ,
                                  float normalX, float normalY, float normalZ,
                                  float maxDistance) {
    auto node = getNode(nodeHandle);
    if (!node) return;

    VRODragType type = VRODragType::FixedDistance;
    switch (dragType) {
        case 1: type = VRODragType::FixedDistanceOrigin; break;
        case 2: type = VRODragType::FixedToPlane; break;
        case 3: type = VRODragType::FixedToWorld; break;
        default: type = VRODragType::FixedDistance; break;
    }
    node->setDragType(type);
    node->setDragPlanePoint({ pointX, pointY, pointZ });
    node->setDragPlaneNormal({ normalX, normalY, normalZ });
    node->setDragMaxDistance(maxDistance);
}

// --- Geometries ---

static int viroCreateBox(float width, float height, float length) {
    int h = sNextHandle++;
    sGeometries[h] = VROBox::createBox(width, height, length);
    return h;
}
static int viroCreateSphere(float radius) {
    int h = sNextHandle++;
    sGeometries[h] = VROSphere::createSphere(radius, 20, 20, true);
    return h;
}
// viroCreateSphere keeps its signature for older callers; this takes the segment
// counts and facing that ViroSphere's props set on native.
static int viroCreateSphereEx(float radius, int widthSegments, int heightSegments, bool facesOutward) {
    int h = sNextHandle++;
    sGeometries[h] = VROSphere::createSphere(radius, widthSegments, heightSegments, facesOutward);
    return h;
}
// B6. A surface with explicit UVs, so a caller can crop the texture into the
// quad instead of stretching it — what imageClipMode ClipToBounds does on a
// device. Separate from viroCreateSurface rather than extra parameters on it:
// a binary that predates this would silently read the extra arguments as
// garbage, where a missing function is something the caller can detect.
static int viroCreateSurfaceUV(float width, float height,
                               float u0, float v0, float u1, float v1) {
    int h = sNextHandle++;
    sGeometries[h] = VROSurface::createSurface(width, height, u0, v0, u1, v1);
    return h;
}

static int viroCreateSurface(float width, float height) {
    int h = sNextHandle++;
    sGeometries[h] = VROSurface::createSurface(width, height);
    return h;
}

// Minimal UTF-8 → wstring decoder (emscripten wchar_t is 32-bit / UTF-32).
// Handles the full BMP + astral planes; malformed bytes are skipped.
static std::wstring utf8ToWString(const std::string &s) {
    std::wstring out;
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char) s[i];
        uint32_t cp;
        int extra;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c >> 5) == 0x6) { cp = c & 0x1F; extra = 1; }
        else if ((c >> 4) == 0xE) { cp = c & 0x0F; extra = 2; }
        else if ((c >> 3) == 0x1E) { cp = c & 0x07; extra = 3; }
        else { i++; continue; }
        if (i + extra >= n) break;
        for (int k = 0; k < extra; k++) {
            cp = (cp << 6) | ((unsigned char) s[i + 1 + k] & 0x3F);
        }
        out.push_back((wchar_t) cp);
        i += extra + 1;
    }
    return out;
}

// Alignment/linebreak/clip/stroke are int-coded to match VROText's enums, and
// colors are RGBA in [0,1].
// hAlign: 0 Left, 1 Right, 2 Center | vAlign: 0 Top, 1 Bottom, 2 Center
// lineBreak: 0 WordWrap, 1 CharWrap, 2 Justify, 3 None | clip: 0 ClipToBounds, 1 None
// stroke: 0 None, 1 Outline, 2 DropShadow
static int buildText(std::string text, std::string typefaces, int fontSize, VROFontStyle style,
                     VROFontWeight weight, VROVector4f color, float extrusion,
                     int stroke, int strokeWidth, VROVector4f strokeColor,
                     float width, float height, int hAlign, int vAlign, int lineBreak,
                     int clipMode, int maxLines) {
    if (!sScene) return 0;

    VROTextHorizontalAlignment h;
    switch (hAlign) {
        case 1: h = VROTextHorizontalAlignment::Right; break;
        case 2: h = VROTextHorizontalAlignment::Center; break;
        default: h = VROTextHorizontalAlignment::Left; break;
    }
    VROTextVerticalAlignment v;
    switch (vAlign) {
        case 1: v = VROTextVerticalAlignment::Bottom; break;
        case 2: v = VROTextVerticalAlignment::Center; break;
        default: v = VROTextVerticalAlignment::Top; break;
    }
    VROLineBreakMode lb;
    switch (lineBreak) {
        case 1: lb = VROLineBreakMode::CharWrap; break;
        case 2: lb = VROLineBreakMode::Justify; break;
        case 3: lb = VROLineBreakMode::None; break;
        default: lb = VROLineBreakMode::WordWrap; break;
    }
    VROTextClipMode clip = (clipMode == 1) ? VROTextClipMode::None : VROTextClipMode::ClipToBounds;
    VROTextOuterStroke outer = stroke == 1 ? VROTextOuterStroke::Outline
                             : stroke == 2 ? VROTextOuterStroke::DropShadow
                             : VROTextOuterStroke::None;

    std::shared_ptr<VROText> textGeom = std::make_shared<VROText>(
        utf8ToWString(text), typefaces, fontSize, style, weight, color, extrusion,
        outer, strokeWidth, strokeColor, width, height,
        h, v, lb, clip, maxLines, sScene->getDriver());
    textGeom->update();

    int handle = sNextHandle++;
    sGeometries[handle] = textGeom;
    return handle;
}

// Create a text geometry in the regular system face (kWebSystemFont, so the face
// this build carries is decided in one place).
static int viroCreateText(std::string text, float width, float height, int fontSize,
                          int hAlign, int vAlign, int lineBreak, int clipMode, int maxLines,
                          float r, float g, float b, float a) {
    return buildText(text, kWebSystemFont, fontSize, VROFontStyle::Normal, VROFontWeight::Regular,
                     {r, g, b, a}, 0, 0, 2, {1, 1, 1, 1}, width, height,
                     hAlign, vAlign, lineBreak, clipMode, maxLines);
}

static float numberOr(const emscripten::val &o, const char *key, float fallback) {
    emscripten::val v = o[key];
    return v.isNumber() ? v.as<float>() : fallback;
}

static VROVector4f colorOr(const emscripten::val &o, const char *key, VROVector4f fallback) {
    emscripten::val c = o[key];
    if (c.isUndefined() || c.isNull()) return fallback;
    return { numberOr(c, "r", 1), numberOr(c, "g", 1), numberOr(c, "b", 1), numberOr(c, "a", 1) };
}

// viroCreateText with the style a ViroText can set. `o` holds the same fields by
// name plus typefaces (a comma-separated family list, falling back to the system
// face), weight (100-900), italic, extrusion, and stroke, strokeWidth (glyph
// pixels) and strokeColor. A weight or style other than the regular one draws in
// the face viroTextFaceFile names, which the caller writes into the FS first.
static int viroCreateStyledText(std::string text, emscripten::val o) {
    emscripten::val family = o["typefaces"];
    std::string typefaces = family.isString() ? family.as<std::string>() : "";
    if (typefaces.empty()) typefaces = kWebSystemFont;
    int weight = (int) std::lround(numberOr(o, "weight", 400) / 100.0f) * 100;
    weight = std::max(100, std::min(900, weight));
    return buildText(text, typefaces, (int) numberOr(o, "fontSize", 18),
                     o["italic"].isTrue() ? VROFontStyle::Italic : VROFontStyle::Normal,
                     (VROFontWeight) weight, colorOr(o, "color", {1, 1, 1, 1}),
                     numberOr(o, "extrusion", 0), (int) numberOr(o, "stroke", 0),
                     (int) numberOr(o, "strokeWidth", 2), colorOr(o, "strokeColor", {1, 1, 1, 1}),
                     numberOr(o, "width", 1), numberOr(o, "height", 1),
                     (int) numberOr(o, "hAlign", 0), (int) numberOr(o, "vAlign", 0),
                     (int) numberOr(o, "lineBreak", 0), (int) numberOr(o, "clipMode", 0),
                     (int) numberOr(o, "maxLines", 0));
}

// The face file (no suffix) a text at this weight and style draws in.
static std::string viroTextFaceFile(int weight, bool italic) {
    return VROTypefaceWasm::systemFaceFile((VROFontWeight) weight,
                                           italic ? VROFontStyle::Italic : VROFontStyle::Normal);
}
// Create a polyline from a flat [x,y,z, x,y,z, …] point list, with a thickness.
static int viroCreatePolyline(emscripten::val points, float thickness) {
    std::vector<float> f = emscripten::convertJSArrayToNumberVector<float>(points);
    std::vector<VROVector3f> path;
    for (size_t i = 0; i + 2 < f.size(); i += 3) {
        path.push_back({ f[i], f[i + 1], f[i + 2] });
    }
    int h = sNextHandle++;
    sGeometries[h] = VROPolyline::createPolyline(path, thickness);
    return h;
}

// Create a filled polygon from a flat [x,y,z, …] perimeter point list.
static int viroCreatePolygon(emscripten::val points) {
    std::vector<float> f = emscripten::convertJSArrayToNumberVector<float>(points);
    std::vector<VROVector3f> path;
    for (size_t i = 0; i + 2 < f.size(); i += 3) {
        path.push_back({ f[i], f[i + 1], f[i + 2] });
    }
    int h = sNextHandle++;
    sGeometries[h] = VROPolygon::createPolygon(path);
    return h;
}

// viroCreatePolygon with ViroPolygon's holes and uvCoordinates. `holes` is an
// array of flat [x,y,z, …] lists, one per hole.
static int viroCreatePolygonEx(emscripten::val points, emscripten::val holes,
                               float u0, float v0, float u1, float v1) {
    auto toPath = [](emscripten::val list) {
        std::vector<float> f = emscripten::convertJSArrayToNumberVector<float>(list);
        std::vector<VROVector3f> path;
        for (size_t i = 0; i + 2 < f.size(); i += 3) {
            path.push_back({ f[i], f[i + 1], f[i + 2] });
        }
        return path;
    };
    std::vector<std::vector<VROVector3f>> holePaths;
    int holeCount = holes["length"].as<int>();
    for (int i = 0; i < holeCount; i++) {
        holePaths.push_back(toPath(holes[i]));
    }
    int h = sNextHandle++;
    sGeometries[h] = VROPolygon::createPolygon(toPath(points), holePaths, u0, v0, u1, v1);
    return h;
}

// Create a custom mesh. vertices/normals are flat [x,y,z,…]; texcoords are flat
// [u,v,…]; indices are a flat triangle-index list. normals/texcoords may be empty.
static int viroCreateGeometry(emscripten::val vertices, emscripten::val normals,
                              emscripten::val texcoords, emscripten::val indices) {
    std::vector<float> v = emscripten::convertJSArrayToNumberVector<float>(vertices);
    std::vector<float> n = emscripten::convertJSArrayToNumberVector<float>(normals);
    std::vector<float> t = emscripten::convertJSArrayToNumberVector<float>(texcoords);
    std::vector<uint32_t> idx = emscripten::convertJSArrayToNumberVector<uint32_t>(indices);
    if (v.empty() || idx.empty()) return 0;

    int vertexCount = (int) v.size() / 3;
    std::vector<std::shared_ptr<VROGeometrySource>> sources;
    std::vector<std::shared_ptr<VROGeometryElement>> elements;

    auto vData = std::make_shared<VROData>((void *) v.data(), (int)(v.size() * sizeof(float)));
    sources.push_back(std::make_shared<VROGeometrySource>(
        vData, VROGeometrySourceSemantic::Vertex, vertexCount, true, 3, 4, 0, 12));
    if (!n.empty()) {
        auto nData = std::make_shared<VROData>((void *) n.data(), (int)(n.size() * sizeof(float)));
        sources.push_back(std::make_shared<VROGeometrySource>(
            nData, VROGeometrySourceSemantic::Normal, (int) n.size() / 3, true, 3, 4, 0, 12));
    }
    if (!t.empty()) {
        auto tData = std::make_shared<VROData>((void *) t.data(), (int)(t.size() * sizeof(float)));
        sources.push_back(std::make_shared<VROGeometrySource>(
            tData, VROGeometrySourceSemantic::Texcoord, (int) t.size() / 2, true, 2, 4, 0, 8));
    }

    auto iData = std::make_shared<VROData>((void *) idx.data(), (int)(idx.size() * sizeof(uint32_t)));
    elements.push_back(std::make_shared<VROGeometryElement>(
        iData, VROGeometryPrimitiveType::Triangle, (int) idx.size() / 3, 4, false));

    int handle = sNextHandle++;
    sGeometries[handle] = std::make_shared<VROGeometry>(sources, elements);
    return handle;
}

// One element per submesh, as native ViroGeometry builds them: indices is every
// submesh's indices end to end, counts the length of each. Each submesh takes
// the material at its own index (VROGeometry wraps past the last one).
static int viroCreateGeometrySubmeshes(emscripten::val vertices, emscripten::val normals,
                                       emscripten::val texcoords, emscripten::val indices,
                                       emscripten::val counts) {
    std::vector<float> v = emscripten::convertJSArrayToNumberVector<float>(vertices);
    std::vector<float> n = emscripten::convertJSArrayToNumberVector<float>(normals);
    std::vector<float> t = emscripten::convertJSArrayToNumberVector<float>(texcoords);
    std::vector<uint32_t> idx = emscripten::convertJSArrayToNumberVector<uint32_t>(indices);
    std::vector<int> sizes = emscripten::convertJSArrayToNumberVector<int>(counts);
    if (v.empty() || idx.empty()) return 0;

    int vertexCount = (int) v.size() / 3;
    std::vector<std::shared_ptr<VROGeometrySource>> sources;
    auto vData = std::make_shared<VROData>((void *) v.data(), (int)(v.size() * sizeof(float)));
    sources.push_back(std::make_shared<VROGeometrySource>(
        vData, VROGeometrySourceSemantic::Vertex, vertexCount, true, 3, 4, 0, 12));
    if (!n.empty()) {
        auto nData = std::make_shared<VROData>((void *) n.data(), (int)(n.size() * sizeof(float)));
        sources.push_back(std::make_shared<VROGeometrySource>(
            nData, VROGeometrySourceSemantic::Normal, (int) n.size() / 3, true, 3, 4, 0, 12));
    }
    if (!t.empty()) {
        auto tData = std::make_shared<VROData>((void *) t.data(), (int)(t.size() * sizeof(float)));
        sources.push_back(std::make_shared<VROGeometrySource>(
            tData, VROGeometrySourceSemantic::Texcoord, (int) t.size() / 2, true, 2, 4, 0, 8));
    }

    // One element per entry, empty or short ones too (native VRTGeometry does the
    // same), so every later submesh keeps the material at its own index.
    std::vector<std::shared_ptr<VROGeometryElement>> elements;
    size_t offset = 0;
    bool anyTriangles = false;
    for (int size : sizes) {
        size_t count = size > 0 ? (size_t) size : 0;
        if (offset + count > idx.size()) break;
        int triangles = (int) count / 3;
        auto iData = std::make_shared<VROData>((void *) (idx.data() + offset),
                                               (int) (triangles * 3 * sizeof(uint32_t)));
        elements.push_back(std::make_shared<VROGeometryElement>(
            iData, VROGeometryPrimitiveType::Triangle, triangles, 4, false));
        anyTriangles = anyTriangles || triangles > 0;
        offset += count;
    }
    if (!anyTriangles) return 0;

    int handle = sNextHandle++;
    sGeometries[handle] = std::make_shared<VROGeometry>(sources, elements);
    return handle;
}

// Every material at once, as native's materials prop: a box with six takes one
// per face (VROBox rebuilds its elements when the count moves between 1 and 6).
static void viroSetGeometryMaterials(int geometry, emscripten::val materials) {
    auto g = getGeometry(geometry);
    if (!g) return;
    std::vector<int> handles = emscripten::convertJSArrayToNumberVector<int>(materials);
    std::vector<std::shared_ptr<VROMaterial>> list;
    for (int h : handles) {
        if (auto m = getMaterial(h)) list.push_back(m);
    }
    if (!list.empty()) g->setMaterials(list);
}

static void viroSetGeometryMaterial(int geometry, int material) {
    auto g = getGeometry(geometry);
    auto m = getMaterial(material);
    if (g && m) {
        std::vector<std::shared_ptr<VROMaterial>> materials = { m };
        g->setMaterials(materials);
    }
}
static void viroDestroyGeometry(int geometry) {
    sGeometries.erase(geometry);
}

// --- Materials ---

static int viroCreateMaterial() {
    int h = sNextHandle++;
    sMaterials[h] = std::make_shared<VROMaterial>();
    return h;
}
// Which properties a material was given, so a shader override copies only those
// onto a model, as the native bridges copy only the keys the material was
// registered with. A VROMaterial cannot tell: one built from nothing but shader
// modifiers still reports a white diffuse, which would white out a textured
// model. viro calls each setter only for a key the material names.
enum WebAuthored {
    kAuthoredAlpha = 1 << 0,
    kAuthoredBloom = 1 << 1,
    kAuthoredChromaKey = 1 << 2,
    kAuthoredDiffuseColor = 1 << 3,
    kAuthoredDiffuseIntensity = 1 << 4,
    kAuthoredShininess = 1 << 5,
    kAuthoredRoughness = 1 << 6,
    kAuthoredMetalness = 1 << 7,
    kAuthoredBlendMode = 1 << 8,
    kAuthoredCullMode = 1 << 9,
    kAuthoredWritesDepth = 1 << 10,
    kAuthoredReadsDepth = 1 << 11,
    kAuthoredEmissionColor = 1 << 12,
    // One bit per viroSetMaterialTexture channel, from here.
    kAuthoredTexture0 = 1 << 13,
};
static std::unordered_map<const VROMaterial *, int> sAuthored;
static void markAuthored(const std::shared_ptr<VROMaterial> &m, int bits) { sAuthored[m.get()] |= bits; }

static void viroSetMaterialDiffuseColor(int material, float r, float g, float b, float a) {
    auto m = getMaterial(material);
    if (!m) return;
    m->getDiffuse().setColor({r, g, b, a});
    markAuthored(m, kAuthoredDiffuseColor);
}
// Also scales an emission texture, so one without a colour stays black.
static void viroSetMaterialEmissionColor(int material, float r, float g, float b) {
    auto m = getMaterial(material);
    if (!m) return;
    m->getEmission().setColor({r, g, b, 1.0});
    markAuthored(m, kAuthoredEmissionColor);
}
// model: 0=Constant, 1=Lambert, 2=Blinn, 3=Phong, 4=PhysicallyBased
static void viroSetMaterialLightingModel(int material, int model) {
    auto m = getMaterial(material);
    if (!m) return;
    switch (model) {
        case 0: m->setLightingModel(VROLightingModel::Constant); break;
        case 1: m->setLightingModel(VROLightingModel::Lambert); break;
        case 2: m->setLightingModel(VROLightingModel::Blinn); break;
        case 3: m->setLightingModel(VROLightingModel::Phong); break;
        case 4: m->setLightingModel(VROLightingModel::PhysicallyBased); break;
        default: break;
    }
}
static void viroDestroyMaterial(int material) {
    if (auto m = getMaterial(material)) sAuthored.erase(m.get());
    sMaterials.erase(material);
    sShaderOverrideCopies.erase(material);
}

// Scalar material properties.
static void viroSetMaterialShininess(int material, float shininess) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setShininess(shininess);
    markAuthored(m, kAuthoredShininess);
}
static void viroSetMaterialFresnelExponent(int material, float fresnel) {
    if (auto m = getMaterial(material)) m->setFresnelExponent(fresnel);
}
static void viroSetMaterialRoughness(int material, float roughness) {
    auto m = getMaterial(material);
    if (!m) return;
    m->getRoughness().setColor({roughness, roughness, roughness, 1.0});
    markAuthored(m, kAuthoredRoughness);
}
static void viroSetMaterialMetalness(int material, float metalness) {
    auto m = getMaterial(material);
    if (!m) return;
    m->getMetalness().setColor({metalness, metalness, metalness, 1.0});
    markAuthored(m, kAuthoredMetalness);
}
static void viroSetMaterialDiffuseIntensity(int material, float intensity) {
    auto m = getMaterial(material);
    if (!m) return;
    m->getDiffuse().setIntensity(intensity);
    markAuthored(m, kAuthoredDiffuseIntensity);
}
// mode: 0=Back, 1=Front, 2=None (VROCullMode)
static void viroSetMaterialCullMode(int material, int mode) {
    auto m = getMaterial(material);
    if (!m) return;
    switch (mode) {
        case 1: m->setCullMode(VROCullMode::Front); break;
        case 2: m->setCullMode(VROCullMode::None); break;
        default: m->setCullMode(VROCullMode::Back); break;
    }
    markAuthored(m, kAuthoredCullMode);
}
// mode: 0=None,1=Alpha,2=Add,3=Multiply,4=Subtract,5=Screen (VROBlendMode)
static void viroSetMaterialBlendMode(int material, int mode) {
    auto m = getMaterial(material);
    if (!m) return;
    switch (mode) {
        case 1: m->setBlendMode(VROBlendMode::Alpha); break;
        case 2: m->setBlendMode(VROBlendMode::Add); break;
        case 3: m->setBlendMode(VROBlendMode::Multiply); break;
        case 4: m->setBlendMode(VROBlendMode::Subtract); break;
        case 5: m->setBlendMode(VROBlendMode::Screen); break;
        default: m->setBlendMode(VROBlendMode::None); break;
    }
    markAuthored(m, kAuthoredBlendMode);
}
static void viroSetMaterialWritesToDepthBuffer(int material, bool writes) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setWritesToDepthBuffer(writes);
    markAuthored(m, kAuthoredWritesDepth);
}
static void viroSetMaterialReadsFromDepthBuffer(int material, bool reads) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setReadsFromDepthBuffer(reads);
    markAuthored(m, kAuthoredReadsDepth);
}
static void viroSetMaterialTransparency(int material, float alpha) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setTransparency(alpha);
    markAuthored(m, kAuthoredAlpha);
}
// Under 0 takes the material out of the bloom pass, as native's default -1 does.
static void viroSetMaterialBloomThreshold(int material, float threshold) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setBloomThreshold(threshold);
    markAuthored(m, kAuthoredBloom);
}
// mask: VROColorMask bits (Red 1, Green 2, Blue 4, Alpha 8).
static void viroSetMaterialColorWriteMask(int material, int mask) {
    if (auto m = getMaterial(material)) m->setColorWriteMask((VROColorMask) (mask & VROColorMaskAll));
}
static void viroSetMaterialChromaKey(int material, bool enabled, float r, float g, float b) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setChromaKeyFilteringColor({r, g, b});
    m->setChromaKeyFilteringEnabled(enabled);
    markAuthored(m, kAuthoredChromaKey);
}

// entryPoint: "geometry"|"vertex"|"surface"|"fragment"|"lightingModel"|"image".
// Mirrors parseShaderEntryPoint in capi/Material_JNI.cpp (kept local rather than
// reused across that file's JNI macros, since this file has no JNI dependency
// otherwise); unknown names fall back to Fragment, same as the JNI side.
static VROShaderEntryPoint webParseShaderEntryPoint(const std::string &name) {
    if (name == "geometry") return VROShaderEntryPoint::Geometry;
    if (name == "vertex") return VROShaderEntryPoint::Vertex;
    if (name == "surface") return VROShaderEntryPoint::Surface;
    if (name == "fragment") return VROShaderEntryPoint::Fragment;
    if (name == "lightingModel") return VROShaderEntryPoint::LightingModel;
    if (name == "image") return VROShaderEntryPoint::Image;
    pwarn("viroAddMaterialShaderModifier: unknown entry point [%s], defaulting to Fragment", name.c_str());
    return VROShaderEntryPoint::Fragment;
}

// shaderCode is the modifier body, with any `uniforms` block already prepended
// by the JS bridge (same convention as MaterialManager.java's
// parseShaderModifiers: uniforms + "\n" + body) — this API takes one blob of
// GLSL text and splits it into lines the way VROShaderModifier expects.
// varyings is an optional JS array of strings; pass undefined/null for none.
static void viroAddMaterialShaderModifier(int material, std::string entryPoint, std::string shaderCode,
                                           emscripten::val varyings,
                                           bool requiresSceneDepth, bool requiresCameraTexture) {
    auto m = getMaterial(material);
    if (!m) return;

    VROShaderEntryPoint entry = webParseShaderEntryPoint(entryPoint);

    std::vector<std::string> lines;
    std::stringstream ss(shaderCode);
    std::string line;
    while (std::getline(ss, line)) {
        lines.push_back(line);
    }

    std::vector<std::string> varyingsVec;
    if (!varyings.isNull() && !varyings.isUndefined()) {
        int len = varyings["length"].as<int>();
        for (int i = 0; i < len; i++) {
            varyingsVec.push_back(varyings[i].as<std::string>());
        }
    }

    // Match the JNI side: shader modifiers are added synchronously, so disable
    // thread-restriction the same way the immutable-material constructor does.
    m->setThreadRestrictionEnabled(false);
    auto modifier = std::make_shared<VROShaderModifier>(entry, lines);
    if (!varyingsVec.empty()) {
        modifier->setVaryings(varyingsVec);
    }
    modifier->setRequiresSceneDepth(requiresSceneDepth);
    modifier->setRequiresCameraTexture(requiresCameraTexture);
    m->addShaderModifier(modifier);
    m->setThreadRestrictionEnabled(true);
}
static void viroRemoveAllMaterialShaderModifiers(int material) {
    if (auto m = getMaterial(material)) m->removeAllShaderModifiers();
}

// Dynamic shader-uniform updates (ViroMaterials.updateShaderUniform). Mirrors
// MaterialManager.java's updateShaderUniform: it does the type-string
// dispatch itself (float/vec3/vec4/mat4/sampler2D — there is no vec2 here,
// matching the native bridge, which has no VROMaterial vec2 overload either)
// and calls straight into VROMaterial::setShaderUniform. That just stores the
// value in a map on the material; VROMaterialShaderBinding::bindMaterialUniforms
// re-pushes every entry to the GL uniform of the same name every frame, so
// there's no per-frame work to do here and no thread hop needed (this file is
// synchronous, unlike the JNI/ObjC bridges these mirror).
static bool materialSetsUniform(const VROMaterial &m, const std::string &name) {
    return m.getShaderUniformFloats().count(name) || m.getShaderUniformVec2s().count(name) ||
           m.getShaderUniformVec3s().count(name) || m.getShaderUniformVec4s().count(name) ||
           m.getShaderUniformMat4s().count(name) || m.getShaderUniformTextures().count(name);
}

// Forwards a uniform set on `m` to the copies viroSetShaderOverrides merged from
// it as a baseline, except where one of the node's overrides sets the same
// uniform, since the override is merged on top.
template <typename T>
static void setUniformOnBaselineCopies(const std::shared_ptr<VROMaterial> &m, const std::string &name, const T &value) {
    for (const auto &node : sShaderOverrideBaselines) {
        auto layers = sShaderOverrideLayers.find(node.first);
        auto applied = sShaderOverrideApplied.find(node.first);
        if (layers == sShaderOverrideLayers.end() || applied == sShaderOverrideApplied.end()) continue;
        bool overridden = false;
        for (int handle : layers->second) {
            auto layer = getMaterial(handle);
            if (layer && layer != m && materialSetsUniform(*layer, name)) overridden = true;
        }
        if (overridden) continue;
        for (const auto &geometry : node.second) {
            auto merged = applied->second.find(geometry.first);
            if (merged == applied->second.end()) continue;
            for (size_t i = 0; i < geometry.second.size() && i < merged->second.size(); i++) {
                if (geometry.second[i] == m) merged->second[i]->setShaderUniform(name, value);
            }
        }
    }
}

template <typename T>
static void setShaderUniformWithCopies(int material, const std::string &name, const T &value) {
    auto m = getMaterial(material);
    if (!m) return;
    m->setShaderUniform(name, value);
    setUniformOnBaselineCopies(m, name, value);

    auto it = sShaderOverrideCopies.find(material);
    if (it == sShaderOverrideCopies.end()) return;
    auto &copies = it->second;
    copies.erase(std::remove_if(copies.begin(), copies.end(),
                                [](const std::weak_ptr<VROMaterial> &c) { return c.expired(); }),
                 copies.end());
    // On a node where a layer merged after this one sets the same uniform, the
    // copies keep that layer's value (as in setUniformOnBaselineCopies).
    std::set<const VROMaterial *> overridden;
    for (const auto &node : sShaderOverrideLayers) {
        auto applied = sShaderOverrideApplied.find(node.first);
        if (applied == sShaderOverrideApplied.end()) continue;
        bool seen = false, later = false;
        for (int handle : node.second) {
            if (handle == material) {
                seen = true;
                later = false;
                continue;
            }
            auto layer = getMaterial(handle);
            if (seen && layer && layer != m && materialSetsUniform(*layer, name)) later = true;
        }
        if (!later) continue;
        for (const auto &geometry : applied->second) {
            for (const auto &copy : geometry.second) overridden.insert(copy.get());
        }
    }
    for (const auto &weak : copies) {
        auto copy = weak.lock();
        if (copy && !overridden.count(copy.get())) copy->setShaderUniform(name, value);
    }
}

static void viroSetMaterialShaderUniformFloat(int material, std::string name, float value) {
    setShaderUniformWithCopies(material, name, value);
}
static void viroSetMaterialShaderUniformVec2(int material, std::string name, float x, float y) {
    setShaderUniformWithCopies(material, name, VROVector2f(x, y));
}
static void viroSetMaterialShaderUniformVec3(int material, std::string name, float x, float y, float z) {
    setShaderUniformWithCopies(material, name, VROVector3f(x, y, z));
}
static void viroSetMaterialShaderUniformVec4(int material, std::string name, float x, float y, float z, float w) {
    setShaderUniformWithCopies(material, name, VROVector4f(x, y, z, w));
}
// matrix: JS array/typed array of 16 floats, matching VROMatrix4f's flat-array constructor.
static void viroSetMaterialShaderUniformMat4(int material, std::string name, emscripten::val matrix) {
    if (!getMaterial(material)) return;
    std::vector<float> elements = emscripten::convertJSArrayToNumberVector<float>(matrix);
    if (elements.size() != 16) {
        pwarn("viroSetMaterialShaderUniformMat4: matrix must have 16 elements, got %zu", elements.size());
        return;
    }
    setShaderUniformWithCopies(material, name, VROMatrix4f(elements.data()));
}

// --- Physics ---
//
// Bullet was compiled and linked into this binary from the start and nothing
// reached it: every scene on web ran with no physics at all, and the host said
// so through its capability report rather than because it had to.
//
// The scene switch is honoured here rather than left to the engine. VROScene
// creates a physics world on demand at its own -9.81 the first time anything
// asks for one, so a body attached while the scene's physics is off would
// simulate anyway — exactly the bug the native side had to fix once already.
// viroSetPhysicsWorld(enabled=false) is therefore a real instruction, not a
// no-op: it detaches every body it knows about.

static bool sPhysicsEnabled = false;
// physicsWorld.drawBounds, kept so a world made later still gets it.
static bool sPhysicsDebugDraw = false;

/** Reports a collision to JS as (viroTag of A, viroTag of B, point, normal). */
static emscripten::val sCollisionCallback = emscripten::val::undefined();
static void viroSetCollisionCallback(emscripten::val cb) {
    sCollisionCallback = cb;
}

class WebPhysicsDelegate : public VROPhysicsBodyDelegate {
public:
    explicit WebPhysicsDelegate(std::string tag) : _tag(std::move(tag)) {}
    void onCollided(std::string bodyBKey, VROPhysicsBody::VROCollision collision) override {
        if (sCollisionCallback.isUndefined() || sCollisionCallback.isNull()) {
            return;
        }
        sCollisionCallback(_tag, collision.collidedBodyTag,
                           collision.collidedPoint.x, collision.collidedPoint.y,
                           collision.collidedPoint.z,
                           collision.collidedNormal.x, collision.collidedNormal.y,
                           collision.collidedNormal.z);
    }
private:
    std::string _tag;
};

// Bodies by node handle, so a scene teardown or a switch-off can detach them.
static std::unordered_map<int, std::shared_ptr<VROPhysicsBody>> sPhysicsBodies;
static std::unordered_map<int, std::shared_ptr<WebPhysicsDelegate>> sPhysicsDelegates;

/**
 The scene's physics world.

 `create` is false everywhere the answer "there isn't one" is the right one:
 VROScene builds a world on demand and VROScene::computePhysics only steps when
 one exists, so asking for it is what starts the simulation. A scene whose author
 switched physics off must never reach the creating branch, or it simulates at
 virocore's own -9.81 regardless — the bug the native side already had to fix.
 */
static std::shared_ptr<VROPhysicsWorld> physicsWorld(bool create) {
    if (!sScene) return nullptr;
    std::shared_ptr<VROScene> scene = sScene->getScene();
    if (!scene) return nullptr;
    if (!create && !scene->hasPhysicsWorld()) return nullptr;
    return scene->getPhysicsWorld();
}

static void viroSetPhysicsWorld(bool enabled, float gx, float gy, float gz) {
    sPhysicsEnabled = enabled;
    // Only create a world when switching physics ON. Off means: if one exists,
    // empty it; if not, leave it that way and nothing ever steps.
    auto world = physicsWorld(enabled);
    if (!world) return;

    // Only a body whose node is in the scene is in the world: setScene adds and
    // removes the rest as their nodes are attached and detached.
    auto inScene = [](int handle) {
        auto node = getNode(handle);
        return node && node->getScene();
    };
    if (!enabled) {
        // Detach rather than merely stop: the world keeps stepping whatever it
        // holds, so leaving the bodies in would simulate a scene whose author
        // switched physics off.
        for (auto &entry : sPhysicsBodies) {
            if (inScene(entry.first)) world->removePhysicsBody(entry.second);
        }
        return;
    }
    world->setGravity({ gx, gy, gz });
    world->setDebugDrawVisible(sPhysicsDebugDraw);
    for (auto &entry : sPhysicsBodies) {
        // Remove first: this runs again on every scene change and on a hot
        // reload, and the world rejects a body it already holds.
        if (!inScene(entry.first)) continue;
        world->removePhysicsBody(entry.second);
        world->addPhysicsBody(entry.second);
    }
}

// type: 0 static, 1 kinematic, 2 dynamic.  shapeType: -1 infer from geometry,
// 2 sphere, 3 box (VROShapeType). Box params are HALF spans, as virocore takes
// them and as the native bridges pass them through.
static void viroSetPhysicsBody(int nodeHandle, int type, float mass,
                               int shapeType, emscripten::val shapeParams,
                               std::string tag) {
    auto node = getNode(nodeHandle);
    if (!node) return;

    // Replacing a body rather than adding a second one: a changed collider
    // re-enters here, and the old body would otherwise stay in the world for
    // ever, colliding with things from a shape the author already changed.
    viroClearPhysicsBody(nodeHandle);

    VROPhysicsBody::VROPhysicsBodyType bodyType;
    switch (type) {
        case 1:  bodyType = VROPhysicsBody::VROPhysicsBodyType::Kinematic; break;
        case 2:  bodyType = VROPhysicsBody::VROPhysicsBodyType::Dynamic; break;
        default: bodyType = VROPhysicsBody::VROPhysicsBodyType::Static; break;
    }

    // No shape means "fit the geometry": virocore infers one from the node's
    // bounding box and applies its world scale, which is what the editors
    // measure. Sending a unit box instead is what used to stand a 0.4 m model
    // 0.3 m off the ground.
    std::shared_ptr<VROPhysicsShape> shape;
    if (shapeType >= 0) {
        std::vector<float> params =
            emscripten::convertJSArrayToNumberVector<float>(shapeParams);
        if (shapeType == (int) VROPhysicsShape::VROShapeType::AutoCompound && params.empty()) {
            // The compound inferred from the node's children, which the body
            // regenerates on its next update. Built from the node rather than
            // from a type and no params, which logs an "unsupported type" error.
            shape = std::make_shared<VROPhysicsShape>(node, true);
        } else {
            shape = std::make_shared<VROPhysicsShape>(
                (VROPhysicsShape::VROShapeType) shapeType, params);
        }
    }

    // The tag lives on the node: VROPhysicsBody::getTag() reads it from there,
    // and it is what a collision reports as the other party.
    node->setTag(tag);
    auto body = node->initPhysicsBody(bodyType, mass, shape);
    if (!body) return;

    auto delegate = std::make_shared<WebPhysicsDelegate>(tag);
    body->setPhysicsDelegate(delegate);
    sPhysicsDelegates[nodeHandle] = delegate;
    sPhysicsBodies[nodeHandle] = body;

    // initPhysicsBody already added the body if the node is in the scene, and
    // setScene adds it when the node is attached, so adding it here as well
    // logged "Attempted to add the same physics body twice" for every body.
    if (!sPhysicsEnabled && node->getScene()) {
        if (auto world = physicsWorld(false)) world->removePhysicsBody(body);
    }
}

static void viroSetPhysicsBodyProperties(int nodeHandle, float restitution,
                                         float friction, bool useGravity) {
    auto it = sPhysicsBodies.find(nodeHandle);
    if (it == sPhysicsBodies.end()) return;
    it->second->setRestitution(restitution);
    it->second->setFriction(friction);
    it->second->setUseGravity(useGravity);
}

// isConstant=false is the instant latch the next physics step consumes once.
// A constant velocity is reasserted on the rigid body every frame and gravity
// never gets a turn, which is why Studio sends `instantVelocity`.
static void viroSetPhysicsVelocity(int nodeHandle, float x, float y, float z,
                                   bool isConstant) {
    auto it = sPhysicsBodies.find(nodeHandle);
    if (it == sPhysicsBodies.end()) return;
    it->second->setVelocity({ x, y, z }, isConstant);
}

static void viroApplyPhysicsImpulse(int nodeHandle, float x, float y, float z) {
    auto it = sPhysicsBodies.find(nodeHandle);
    if (it == sPhysicsBodies.end()) return;
    it->second->applyImpulse({ x, y, z }, { 0, 0, 0 });
}

// Native's physicsBody force and torque (VRTNode applyForcesOnBody): applied on
// every step until replaced. forces is [fx, fy, fz, px, py, pz] per force, the
// position relative to the body's centre. A new body (a changed shape) starts
// with none, so the caller sends them again after viroSetPhysicsBody.
static void viroSetPhysicsForces(int nodeHandle, emscripten::val forces,
                                 float tx, float ty, float tz) {
    auto it = sPhysicsBodies.find(nodeHandle);
    if (it == sPhysicsBodies.end()) return;
    std::shared_ptr<VROPhysicsBody> body = it->second;
    body->clearForces();
    std::vector<float> f = emscripten::convertJSArrayToNumberVector<float>(forces);
    for (size_t i = 0; i + 5 < f.size(); i += 6) {
        body->applyForce({ f[i], f[i + 1], f[i + 2] }, { f[i + 3], f[i + 4], f[i + 5] });
    }
    if (tx != 0 || ty != 0 || tz != 0) {
        body->applyTorque({ tx, ty, tz });
    }
}

static void viroApplyPhysicsTorque(int nodeHandle, float x, float y, float z) {
    auto it = sPhysicsBodies.find(nodeHandle);
    if (it == sPhysicsBodies.end()) return;
    it->second->applyTorqueImpulse({ x, y, z });
}

// findCollisionsWithRayAsync / findCollisionsWithShapeAsync: true when anything
// was hit. Each body hit gets an onCollision with rayTag as the other party,
// through the collision callback, as native reports it. Never creates a world.
static bool viroFindCollisionsWithRay(float fx, float fy, float fz, float tx, float ty, float tz,
                                      bool closest, std::string rayTag) {
    auto world = physicsWorld(false);
    if (!world || !sPhysicsEnabled) return false;
    return world->findCollisionsWithRay({ fx, fy, fz }, { tx, ty, tz }, closest, rayTag);
}
static bool viroFindCollisionsWithShape(float fx, float fy, float fz, float tx, float ty, float tz,
                                        int shapeType, emscripten::val shapeParams,
                                        std::string rayTag) {
    auto world = physicsWorld(false);
    if (!world || !sPhysicsEnabled) return false;
    std::vector<float> params = emscripten::convertJSArrayToNumberVector<float>(shapeParams);
    // VROPhysicsShape only logs a bad type or short params and then reads them.
    bool box = shapeType == (int) VROPhysicsShape::VROShapeType::Box && params.size() >= 3;
    bool sphere = shapeType == (int) VROPhysicsShape::VROShapeType::Sphere && params.size() >= 1;
    if (!box && !sphere) return false;
    auto shape = std::make_shared<VROPhysicsShape>((VROPhysicsShape::VROShapeType) shapeType, params);
    return world->findCollisionsWithShape({ fx, fy, fz }, { tx, ty, tz }, shape, rayTag);
}

static void viroSetPhysicsDebugDraw(bool visible) {
    sPhysicsDebugDraw = visible;
    if (auto world = physicsWorld(false)) world->setDebugDrawVisible(visible);
}

static void viroClearPhysicsBody(int nodeHandle) {
    auto it = sPhysicsBodies.find(nodeHandle);
    if (it == sPhysicsBodies.end()) return;
    sPhysicsBodies.erase(it);
    sPhysicsDelegates.erase(nodeHandle);
    // Removes the body from the world when the node is in the scene; a detached
    // node's body is not in it.
    if (auto node = getNode(nodeHandle)) node->clearPhysicsBody();
}

// --- Shader overrides (a registered material merged onto a loaded model) ---
//
// The web counterpart of VRTNode.mm's shader-override merge and
// VRTMergeAuthoredMaterialProperties. The model keeps its own materials; the
// override brings its lighting model, its shader modifiers and uniforms, and each
// other property only where the author set it (sAuthored). A colour without a
// texture tints the model and leaves its texture in place; a material carrying
// only modifiers changes nothing else.
//
// A node handed to the bridge usually draws nothing itself — a loaded model hangs
// its geometry off child nodes — so this walks the subtree rather than reading
// getGeometry() alone.

// sShaderOverrideBaselines (declared with the handle tables) holds, per node, the
// materials each of its geometries carried before the first override landed, so
// re-applying a changed override merges onto the model's own materials again
// rather than compounding onto the previous merge.

static VROMaterialVisual &visualForChannel(VROMaterial &m, int channel) {
    switch (channel) {
        case 1: return m.getSpecular();
        case 2: return m.getNormal();
        case 3: return m.getRoughness();
        case 4: return m.getMetalness();
        case 5: return m.getAmbientOcclusion();
        case 6: return m.getEmission();
        case 7: return m.getReflective();
        default: return m.getDiffuse();
    }
}
static const int kTextureChannels = 8;

static void mergeShaderOverride(const std::shared_ptr<VROMaterial> &source,
                                const std::shared_ptr<VROMaterial> &dest) {
    dest->setLightingModel(source->getLightingModel());

    // Modifiers are added, not replaced: dest is a copy of the model's own
    // material and still carries the loader's modifiers, so clearing them would
    // stop a rigged mesh skinning. Each merge starts from the baseline, so
    // nothing accumulates across applications.
    dest->setThreadRestrictionEnabled(false);
    auto found = sAuthored.find(source.get());
    int authored = found == sAuthored.end() ? 0 : found->second;
    if (authored & kAuthoredShininess) dest->setShininess(source->getShininess());
    if (authored & kAuthoredBlendMode) dest->setBlendMode(source->getBlendMode());
    if (authored & kAuthoredCullMode) dest->setCullMode(source->getCullMode());
    if (authored & kAuthoredWritesDepth) dest->setWritesToDepthBuffer(source->getWritesToDepthBuffer());
    if (authored & kAuthoredReadsDepth) dest->setReadsFromDepthBuffer(source->getReadsFromDepthBuffer());
    if (authored & kAuthoredDiffuseColor) dest->getDiffuse().setColor(source->getDiffuse().getColor());
    if (authored & kAuthoredDiffuseIntensity) dest->getDiffuse().setIntensity(source->getDiffuse().getIntensity());
    if (authored & kAuthoredRoughness) dest->getRoughness().setColor(source->getRoughness().getColor());
    if (authored & kAuthoredMetalness) dest->getMetalness().setColor(source->getMetalness().getColor());
    if (authored & kAuthoredEmissionColor) dest->getEmission().setColor(source->getEmission().getColor());
    for (int channel = 0; channel < kTextureChannels; channel++) {
        if (authored & (kAuthoredTexture0 << channel)) {
            visualForChannel(*dest, channel).setTexture(visualForChannel(*source, channel).getTexture());
        }
    }
    // Native copies no colour write mask onto a model, so neither does this.
    if (authored & kAuthoredAlpha) dest->setTransparency(source->getTransparency());
    if (authored & kAuthoredBloom) dest->setBloomThreshold(source->getBloomThreshold());
    if (authored & kAuthoredChromaKey) {
        dest->setChromaKeyFilteringColor(source->getChromaKeyFilteringColor());
        dest->setChromaKeyFilteringEnabled(source->isChromaKeyFilteringEnabled());
    }
    // Twice over, a modifier declares its uniforms twice and the program fails to
    // compile: a model whose materials and override are the same material, or a
    // baseline that already carries this source's merge.
    for (const auto &modifier : source->getShaderModifiers()) {
        if (!dest->hasShaderModifier(modifier)) dest->addShaderModifier(modifier);
    }
    for (const auto &u : source->getShaderUniformFloats())   dest->setShaderUniform(u.first, u.second);
    for (const auto &u : source->getShaderUniformVec2s())    dest->setShaderUniform(u.first, u.second);
    for (const auto &u : source->getShaderUniformVec3s())    dest->setShaderUniform(u.first, u.second);
    for (const auto &u : source->getShaderUniformVec4s())    dest->setShaderUniform(u.first, u.second);
    for (const auto &u : source->getShaderUniformMat4s())    dest->setShaderUniform(u.first, u.second);
    for (const auto &u : source->getShaderUniformTextures()) dest->setShaderUniform(u.first, u.second);
    dest->setThreadRestrictionEnabled(true);
}

static void applyShaderOverrideToNode(
    const std::shared_ptr<VRONode> &node,
    const std::shared_ptr<VROMaterial> &source,
    std::unordered_map<VROGeometry *, std::vector<std::shared_ptr<VROMaterial>>> &baselines,
    std::vector<std::weak_ptr<VROMaterial>> &copies,
    bool recursive) {

    std::shared_ptr<VROGeometry> geometry = node->getGeometry();
    // An empty material list means the loader has not populated this geometry
    // yet; skipping leaves the baseline unrecorded so a later call still sees the
    // model's own materials rather than adopting an empty set as the original.
    if (geometry && !geometry->getMaterials().empty()) {
        auto baseline = baselines.find(geometry.get());
        if (baseline == baselines.end()) {
            baseline = baselines.emplace(geometry.get(), geometry->getMaterials()).first;
        }
        std::vector<std::shared_ptr<VROMaterial>> merged;
        merged.reserve(baseline->second.size());
        for (const auto &original : baseline->second) {
            auto copy = std::make_shared<VROMaterial>(original);
            mergeShaderOverride(source, copy);
            merged.push_back(copy);
            copies.push_back(copy);
        }
        geometry->setMaterials(merged);
    }

    if (!recursive) return;
    for (const auto &child : node->getChildNodes()) {
        applyShaderOverrideToNode(child, source, baselines, copies, recursive);
    }
}

// recursive: true for a loaded model (every mesh under the node), false for a
// shape (its own geometry only, not its children).
static void viroApplyShaderOverride(int nodeHandle, int materialHandle, bool recursive) {
    auto node = getNode(nodeHandle);
    auto material = getMaterial(materialHandle);
    if (!node || !material) {
        return;
    }
    sShaderOverrideSources[nodeHandle] = materialHandle;
    sShaderOverrideRecursive[nodeHandle] = recursive;
    applyShaderOverrideToNode(node, material, sShaderOverrideBaselines[nodeHandle],
                              sShaderOverrideCopies[materialHandle], recursive);
}

// Puts back the materials the last viroSetShaderOverrides merged onto, on each
// mesh still drawing that merge, and forgets them. A mesh whose materials were
// replaced since (a materials prop, a rebuilt geometry) keeps its new ones.
static void restoreShaderOverrideBaselines(int nodeHandle) {
    auto baselines = sShaderOverrideBaselines.find(nodeHandle);
    auto applied = sShaderOverrideApplied.find(nodeHandle);
    auto node = getNode(nodeHandle);
    if (node && baselines != sShaderOverrideBaselines.end() && applied != sShaderOverrideApplied.end()) {
        std::function<void(const std::shared_ptr<VRONode> &)> restore = [&](const std::shared_ptr<VRONode> &n) {
            std::shared_ptr<VROGeometry> geometry = n->getGeometry();
            if (geometry) {
                auto merged = applied->second.find(geometry.get());
                auto baseline = baselines->second.find(geometry.get());
                if (merged != applied->second.end() && baseline != baselines->second.end() &&
                    geometry->getMaterials() == merged->second) {
                    geometry->setMaterials(baseline->second);
                }
            }
            for (const auto &child : n->getChildNodes()) restore(child);
        };
        restore(node);
    }
    sShaderOverrideBaselines.erase(nodeHandle);
    sShaderOverrideApplied.erase(nodeHandle);
}

// Replaces the node's shader overrides with `handles`, merged in order onto the
// materials its meshes draw now (so the first can be a model's materials prop
// and the second its override), or only restores when `handles` is empty.
// Unlike viroApplyShaderOverride, the baseline is read afresh on every call, so
// materials set since the last call become what the overrides merge onto.
static void setShaderOverrides(int nodeHandle, const std::vector<int> &handles, bool recursive) {
    restoreShaderOverrideBaselines(nodeHandle);
    sShaderOverrideSources.erase(nodeHandle);
    sShaderOverrideLayers.erase(nodeHandle);

    auto node = getNode(nodeHandle);
    std::vector<std::pair<int, std::shared_ptr<VROMaterial>>> sources;
    for (int handle : handles) {
        if (auto material = getMaterial(handle)) sources.emplace_back(handle, material);
    }
    if (!node || sources.empty()) return;
    sShaderOverrideLayers[nodeHandle] = handles;
    sShaderOverrideRecursive[nodeHandle] = recursive;

    for (const auto &source : sources) {
        auto &copies = sShaderOverrideCopies[source.first];
        copies.erase(std::remove_if(copies.begin(), copies.end(),
                                    [](const std::weak_ptr<VROMaterial> &c) { return c.expired(); }),
                     copies.end());
    }
    auto &baselines = sShaderOverrideBaselines[nodeHandle];
    auto &applied = sShaderOverrideApplied[nodeHandle];
    std::function<void(const std::shared_ptr<VRONode> &)> merge = [&](const std::shared_ptr<VRONode> &n) {
        std::shared_ptr<VROGeometry> geometry = n->getGeometry();
        // Empty means the loader has not populated it yet (see applyShaderOverrideToNode).
        if (geometry && !geometry->getMaterials().empty()) {
            // A geometry two nodes share is merged once, from its own materials.
            auto baseline = baselines.find(geometry.get());
            if (baseline == baselines.end()) {
                baseline = baselines.emplace(geometry.get(), geometry->getMaterials()).first;
            }
            std::vector<std::shared_ptr<VROMaterial>> merged;
            merged.reserve(baseline->second.size());
            for (const auto &original : baseline->second) {
                auto copy = std::make_shared<VROMaterial>(original);
                for (const auto &source : sources) {
                    mergeShaderOverride(source.second, copy);
                    sShaderOverrideCopies[source.first].push_back(copy);
                }
                merged.push_back(copy);
            }
            geometry->setMaterials(merged);
            applied[geometry.get()] = merged;
        }
        if (!recursive) return;
        for (const auto &child : n->getChildNodes()) merge(child);
    };
    merge(node);
}

// recursive: as viroApplyShaderOverride.
static void viroSetShaderOverrides(int nodeHandle, emscripten::val materialHandles, bool recursive) {
    setShaderOverrides(nodeHandle, emscripten::convertJSArrayToNumberVector<int>(materialHandles),
                       recursive);
}

static bool shaderOverrideIsRecursive(int nodeHandle) {
    auto it = sShaderOverrideRecursive.find(nodeHandle);
    return it == sShaderOverrideRecursive.end() || it->second;
}

// --- Textures ---

static std::unordered_map<int, std::shared_ptr<VROTexture>> sTextures;
static std::shared_ptr<VROTexture> getTexture(int h) {
    auto it = sTextures.find(h);
    return it == sTextures.end() ? nullptr : it->second;
}

// Create a 2D texture from an RGBA8 pixel buffer passed from JS (Uint8Array).
// sRGB should be true for color (diffuse) textures, false for data maps
// (normal/roughness/metalness/AO).
static int viroCreateTextureRGBA(emscripten::val pixels, int width, int height, bool sRGB) {
    std::vector<uint8_t> bytes = emscripten::convertJSArrayToNumberVector<uint8_t>(pixels);
    auto data = std::make_shared<VROData>(bytes.data(), (int) bytes.size());
    std::vector<std::shared_ptr<VROData>> dataVec = { data };

    int h = sNextHandle++;
    sTextures[h] = std::make_shared<VROTexture>(
        VROTextureType::Texture2D,
        VROTextureFormat::RGBA8,
        VROTextureInternalFormat::RGBA8,
        sRGB,
        VROMipmapMode::Runtime,
        dataVec, width, height, std::vector<uint32_t>());
    return h;
}
// --- Source textures (a <video>, <canvas>, ImageBitmap or VideoFrame, uploaded
// by the GPU) ---
//
// viroCreateTextureRGBA takes bytes, so a camera frame used to reach the GPU by
// way of a 2D canvas, a getImageData readback, two copies into this heap and a
// fresh texture every frame. A source texture is one GL texture for the session
// that the browser fills straight from the element: no readback, no copies in
// the heap, and the feed at the stream's own resolution.

struct WebSourceTexture {
    GLuint name;
    bool sRGB;
    int width;
    int height;
    // Quarter turns clockwise that viroUpdateTextureFromYuv applies to the planes.
    int turns = 0;
};
static std::unordered_map<int, WebSourceTexture> sSourceTextures;

// Upload `source` into GL texture `name`, reallocating only when the size
// changed. Rows go top-first, as the RGBA path uploads them. The 2D binding on
// the active unit is restored, because VRODriverOpenGL caches bindings and would
// otherwise skip a bind it believes is already in place.
EM_JS_DEPS(viro_source_texture, "$GL,$Emval");
EM_JS(int, viro_upload_texture_source, (GLuint name, emscripten::EM_VAL sourceHandle, bool sRGB,
                                        int prevWidth, int prevHeight), {
    var source = Emval.toValue(sourceHandle);
    var w = source.videoWidth || source.displayWidth || source.width || 0;
    var h = source.videoHeight || source.displayHeight || source.height || 0;
    if (!w || !h) return 0;
    var gl = GLctx;
    var previous = gl.getParameter(gl.TEXTURE_BINDING_2D);
    gl.bindTexture(gl.TEXTURE_2D, GL.textures[name]);
    gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
    gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
    if (w !== prevWidth || h !== prevHeight) {
        gl.texImage2D(gl.TEXTURE_2D, 0, sRGB ? gl.SRGB8_ALPHA8 : gl.RGBA8,
                      gl.RGBA, gl.UNSIGNED_BYTE, source);
    } else {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, source);
    }
    gl.bindTexture(gl.TEXTURE_2D, previous);
    // Both sizes fit in 16 bits; pack them so one call answers both.
    return (w << 16) | h;
});

// Fill GL texture `name` from a camera frame's planes, converting YUV to RGB on
// the GPU. A CPU-backed frame handed to texSubImage2D is converted and copied
// whole by the browser, which cost about 30 ms a frame on a Pixel 6 Pro; the
// planes are a third of the bytes and the conversion is one small draw.
//
// `data` is a Uint8Array holding the planes at the given offsets and strides.
// nv12 has one interleaved chroma plane (at uOffset); otherwise U and V are
// separate. kr and kb are the luma coefficients of the frame's matrix. `turns`
// quarter turns clockwise are applied in the same draw, and an odd count gives
// a texture height x width in size. The
// texture is SRGB8_ALPHA8 and GL encodes on write, so the shader decodes first
// and the stored bytes are the frame's own R'G'B'.
//
// GL state is put back where reading it is free. isProgram and the color mask
// and UNPACK_ROW_LENGTH queries each wait for the GPU process (about 6 ms a
// frame together on the same phone), so those are not read: the mask is left
// all-on, which VRODriverOpenGL::willRenderFrame sets every frame anyway, and
// the row length returns to 0, which nothing else here changes.
//
// Returns 1 when the texture was filled, 2 when the context is lost (nothing to
// do), 0 when the layout does not fit the data or the shader failed.
EM_JS(int, viro_upload_texture_yuv, (GLuint name, emscripten::EM_VAL dataHandle,
                                     int width, int height, bool nv12,
                                     int yOffset, int yStride, int uOffset, int uStride,
                                     int vOffset, int vStride, bool fullRange,
                                     float kr, float kb, bool sRGB, int turns,
                                     int prevWidth, int prevHeight), {
    var data = Emval.toValue(dataHandle);
    var gl = GLctx;
    if (gl.isContextLost()) return 2;
    var cw = (width + 1) >> 1;
    var ch = (height + 1) >> 1;
    var planes = nv12
        ? [[width, height, yOffset, yStride, 1], [cw, ch, uOffset, uStride, 2]]
        : [[width, height, yOffset, yStride, 1], [cw, ch, uOffset, uStride, 1], [cw, ch, vOffset, vStride, 1]];
    for (var i = 0; i < planes.length; i++) {
        var p = planes[i];
        if (p[3] < p[0] * p[4] || p[2] + (p[1] - 1) * p[3] + p[0] * p[4] > data.length) return 0;
    }

    var st = Module.viroYuvUpload;
    if (!st || st.gl !== gl) {
        // Nothing made before a lost context is usable after it.
        gl.canvas.addEventListener("webglcontextlost", function() { Module.viroYuvUpload = null; }, { once: true });
        var compile = function(type, source) {
            var shader = gl.createShader(type);
            gl.shaderSource(shader, source);
            gl.compileShader(shader);
            return shader;
        };
        var program = gl.createProgram();
        gl.attachShader(program, compile(gl.VERTEX_SHADER,
            "#version 300 es\n" +
            "uniform int u_turns;\n" +
            "out vec2 v_uv;\n" +
            "void main() {\n" +
            "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n" +
            "  v_uv = u_turns == 1 ? vec2(p.y, 1.0 - p.x) : u_turns == 2 ? 1.0 - p\n" +
            "       : u_turns == 3 ? vec2(1.0 - p.y, p.x) : p;\n" +
            "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n" +
            "}\n"));
        gl.attachShader(program, compile(gl.FRAGMENT_SHADER,
            "#version 300 es\n" +
            "precision highp float;\n" +
            "uniform sampler2D u_y; uniform sampler2D u_u; uniform sampler2D u_v;\n" +
            "uniform bool u_nv12; uniform bool u_full; uniform bool u_encoded; uniform vec2 u_k;\n" +
            "in vec2 v_uv; out vec4 color;\n" +
            "void main() {\n" +
            "  float y = texture(u_y, v_uv).r;\n" +
            "  vec2 c = u_nv12 ? texture(u_u, v_uv).rg : vec2(texture(u_u, v_uv).r, texture(u_v, v_uv).r);\n" +
            "  c -= 128.0 / 255.0;\n" +
            "  if (!u_full) { y = (y - 16.0 / 255.0) * (255.0 / 219.0); c *= 255.0 / 224.0; }\n" +
            "  float r = y + 2.0 * (1.0 - u_k.x) * c.y;\n" +
            "  float b = y + 2.0 * (1.0 - u_k.y) * c.x;\n" +
            "  float g = (y - u_k.x * r - u_k.y * b) / (1.0 - u_k.x - u_k.y);\n" +
            "  vec3 rgb = clamp(vec3(r, g, b), 0.0, 1.0);\n" +
            "  if (u_encoded) rgb = mix(rgb / 12.92, pow((rgb + 0.055) / 1.055, vec3(2.4)), step(0.04045, rgb));\n" +
            "  color = vec4(rgb, 1.0);\n" +
            "}\n"));
        gl.linkProgram(program);
        if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
            if (!gl.isContextLost()) console.warn("viro: camera plane shader failed: " + gl.getProgramInfoLog(program));
            gl.deleteProgram(program);
            return 0;
        }
        var uniform = function(n) { return gl.getUniformLocation(program, n); };
        st = Module.viroYuvUpload = {
            gl: gl, program: program, vao: gl.createVertexArray(), fbo: gl.createFramebuffer(),
            textures: [null, null, null], sizes: ["", "", ""],
            samplers: [uniform("u_y"), uniform("u_u"), uniform("u_v")],
            nv12: uniform("u_nv12"), full: uniform("u_full"), encoded: uniform("u_encoded"), k: uniform("u_k"),
            turns: uniform("u_turns")
        };
    }

    var active = gl.getParameter(gl.ACTIVE_TEXTURE);
    var unpackBuffer = gl.getParameter(gl.PIXEL_UNPACK_BUFFER_BINDING);
    var alignment = gl.getParameter(gl.UNPACK_ALIGNMENT);
    var bound = [];
    gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, null);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
    gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
    for (var i = 0; i < 3; i++) {
        gl.activeTexture(gl.TEXTURE0 + i);
        bound.push(gl.getParameter(gl.TEXTURE_BINDING_2D));
        // NV12 has no third plane; its sampler reads the chroma texture again.
        var p = planes[Math.min(i, planes.length - 1)];
        var size = p[0] + "x" + p[1] + "x" + p[4];
        if (i < planes.length && st.sizes[i] !== size) {
            if (st.textures[i]) gl.deleteTexture(st.textures[i]);
            st.textures[i] = gl.createTexture();
            st.sizes[i] = size;
            gl.bindTexture(gl.TEXTURE_2D, st.textures[i]);
            gl.texStorage2D(gl.TEXTURE_2D, 1, p[4] === 2 ? gl.RG8 : gl.R8, p[0], p[1]);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        }
        gl.bindTexture(gl.TEXTURE_2D, st.textures[Math.min(i, planes.length - 1)]);
        if (i < planes.length) {
            gl.pixelStorei(gl.UNPACK_ROW_LENGTH, p[3] / p[4]);
            gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, p[0], p[1], p[4] === 2 ? gl.RG : gl.RED,
                             gl.UNSIGNED_BYTE, data, p[2]);
        }
    }
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, alignment);
    gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, unpackBuffer);

    var target = GL.textures[name];
    var outWidth = (turns & 1) ? height : width;
    var outHeight = (turns & 1) ? width : height;
    if (outWidth !== prevWidth || outHeight !== prevHeight) {
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, target);
        gl.texImage2D(gl.TEXTURE_2D, 0, sRGB ? gl.SRGB8_ALPHA8 : gl.RGBA8, outWidth, outHeight, 0,
                      gl.RGBA, gl.UNSIGNED_BYTE, null);
        gl.bindTexture(gl.TEXTURE_2D, st.textures[0]);
    }

    var drawFbo = gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING);
    var readFbo = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING);
    var viewport = gl.getParameter(gl.VIEWPORT);
    var program = gl.getParameter(gl.CURRENT_PROGRAM);
    var vao = gl.getParameter(gl.VERTEX_ARRAY_BINDING);
    var caps = [gl.BLEND, gl.DEPTH_TEST, gl.STENCIL_TEST, gl.SCISSOR_TEST, gl.CULL_FACE,
                gl.RASTERIZER_DISCARD, gl.SAMPLE_ALPHA_TO_COVERAGE];
    var enabled = caps.map(function(c) { return gl.isEnabled(c); });
    caps.forEach(function(c) { gl.disable(c); });

    gl.bindFramebuffer(gl.FRAMEBUFFER, st.fbo);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, target, 0);
    gl.viewport(0, 0, outWidth, outHeight);
    gl.colorMask(true, true, true, true);
    gl.useProgram(st.program);
    gl.uniform1i(st.turns, turns);
    for (var i = 0; i < 3; i++) gl.uniform1i(st.samplers[i], i);
    gl.uniform1i(st.nv12, nv12 ? 1 : 0);
    gl.uniform1i(st.full, fullRange ? 1 : 0);
    gl.uniform1i(st.encoded, sRGB ? 1 : 0);
    gl.uniform2f(st.k, kr, kb);
    gl.bindVertexArray(st.vao);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    // Detached, so sampling the texture later is never a feedback loop.
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, null, 0);

    gl.bindVertexArray(vao);
    gl.useProgram(program);
    gl.viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, drawFbo);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, readFbo);
    caps.forEach(function(c, i) { if (enabled[i]) gl.enable(c); });
    for (var i = 0; i < 3; i++) {
        gl.activeTexture(gl.TEXTURE0 + i);
        gl.bindTexture(gl.TEXTURE_2D, bound[i]);
    }
    gl.activeTexture(active);
    return 1;
});

// Create an empty source texture. sRGB as for viroCreateTextureRGBA: true for a
// camera feed or any other color image.
static int viroCreateSourceTexture(bool sRGB) {
    if (!sScene) return 0;
    std::shared_ptr<VRODriverOpenGL> driver = sScene->getDriver();

    GLuint name = 0;
    glGenTextures(1, &name);
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    glBindTexture(GL_TEXTURE_2D, name);
    // No mipmaps: the default minification filter would leave it incomplete.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, (GLuint) previous);

    // sRGB decode is the GL internal format's job (SRGB8_ALPHA8 on upload).
    auto texture = std::make_shared<VROTexture>(VROTextureType::Texture2D,
                                                VROTextureInternalFormat::RGBA8);
    texture->setSubstrate(0, std::unique_ptr<VROTextureSubstrate>(
        new VROTextureSubstrateOpenGL(GL_TEXTURE_2D, name, driver, true)));

    int h = sNextHandle++;
    sTextures[h] = texture;
    sSourceTextures[h] = { name, sRGB, 0, 0 };
    return h;
}

// Fill a source texture from `source`. Returns false when the texture is not a
// source texture or the source has no frame yet (a video before loadeddata).
static bool viroUpdateTextureFromSource(int texture, emscripten::val source) {
    auto it = sSourceTextures.find(texture);
    if (it == sSourceTextures.end()) return false;
    WebSourceTexture &t = it->second;
    int packed = viro_upload_texture_source(t.name, source.as_handle(), t.sRGB,
                                            t.width, t.height);
    if (packed == 0) return false;
    t.width = (packed >> 16) & 0xFFFF;
    t.height = packed & 0xFFFF;
    return true;
}

// Fill a source texture from a camera frame's planes; see viro_upload_texture_yuv.
// matrix: 0 = BT.601, 1 = BT.709, 2 = BT.2020. False when the texture is not a
// source texture, the layout does not fit the data or the shader failed.
static bool viroUpdateTextureFromYuv(int texture, emscripten::val data, int width, int height,
                                     bool nv12, int yOffset, int yStride, int uOffset, int uStride,
                                     int vOffset, int vStride, bool fullRange, int matrix) {
    auto it = sSourceTextures.find(texture);
    if (it == sSourceTextures.end() || width <= 0 || height <= 0) return false;
    WebSourceTexture &t = it->second;
    float kr = matrix == 1 ? 0.2126f : matrix == 2 ? 0.2627f : 0.299f;
    float kb = matrix == 1 ? 0.0722f : matrix == 2 ? 0.0593f : 0.114f;
    int result = viro_upload_texture_yuv(t.name, data.as_handle(), width, height, nv12, yOffset,
                                         yStride, uOffset, uStride, vOffset, vStride, fullRange,
                                         kr, kb, t.sRGB, t.turns, t.width, t.height);
    if (result == 1) {
        t.width = (t.turns & 1) ? height : width;
        t.height = (t.turns & 1) ? width : height;
    }
    return result != 0;
}

// Quarter turns clockwise that viroUpdateTextureFromYuv applies to the planes
// it is given, for a camera whose planes are not upright. The texture comes out
// upright, so an odd count swaps its width and height.
static void viroSetSourceTextureRotation(int texture, int quarterTurns) {
    auto it = sSourceTextures.find(texture);
    if (it != sSourceTextures.end()) it->second.turns = quarterTurns & 3;
}

// mode: 0=Clamp,1=Repeat,2=ClampToBorder,3=Mirror
static VROWrapMode wrapModeValue(int mode) {
    switch (mode) {
        case 1: return VROWrapMode::Repeat;
        case 2: return VROWrapMode::ClampToBorder;
        case 3: return VROWrapMode::Mirror;
        default: return VROWrapMode::Clamp;
    }
}
static void viroSetTextureWrap(int texture, int wrapS, int wrapT) {
    if (auto t = getTexture(texture)) {
        t->setWrapS(wrapModeValue(wrapS));
        t->setWrapT(wrapModeValue(wrapT));
    }
}
// filter: 0=None,1=Nearest,2=Linear
static VROFilterMode filterModeValue(int filter) {
    switch (filter) {
        case 0: return VROFilterMode::None;
        case 1: return VROFilterMode::Nearest;
        default: return VROFilterMode::Linear;
    }
}
static void viroSetTextureFilter(int texture, int minFilter, int magFilter, int mipFilter) {
    if (auto t = getTexture(texture)) {
        t->setMinificationFilter(filterModeValue(minFilter));
        t->setMagnificationFilter(filterModeValue(magFilter));
        t->setMipFilter(filterModeValue(mipFilter));
    }
}
// channel: 0=diffuse,1=specular,2=normal,3=roughness,4=metalness,5=ambientOcclusion,
// 6=emission,7=reflective (a cube texture)
static void viroSetMaterialTexture(int material, int channel, int texture) {
    auto m = getMaterial(material);
    auto t = getTexture(texture);
    if (!m || !t) return;
    if (channel < 0 || channel >= kTextureChannels) channel = 0;
    // VROMaterialVisual::setTexture aborts on a texture type its channel does not take.
    if ((channel == 7) != (t->getType() == VROTextureType::TextureCube)) return;
    visualForChannel(*m, channel).setTexture(t);
    markAuthored(m, kAuthoredTexture0 << channel);
    // A registered material's textures load after the model it overrides has
    // usually been merged, so merge again where this is the current override.
    for (const auto &entry : sShaderOverrideSources) {
        if (entry.second == material) {
            viroApplyShaderOverride(entry.first, material, shaderOverrideIsRecursive(entry.first));
        }
    }
    // The same for a node whose meshes were merged from this material (a shape's
    // `materials`): the merge copied it before the texture arrived. Collected
    // first, as setShaderOverrides erases and re-inserts the node's entries.
    std::vector<std::pair<int, std::vector<int>>> layered;
    for (const auto &entry : sShaderOverrideLayers) {
        bool uses = std::find(entry.second.begin(), entry.second.end(), material) != entry.second.end();
        auto baselines = sShaderOverrideBaselines.find(entry.first);
        if (!uses && baselines != sShaderOverrideBaselines.end()) {
            for (const auto &geometry : baselines->second) {
                if (std::find(geometry.second.begin(), geometry.second.end(), m) != geometry.second.end()) {
                    uses = true;
                    break;
                }
            }
        }
        if (uses) layered.push_back(entry);
    }
    for (const auto &entry : layered) {
        setShaderOverrides(entry.first, entry.second, shaderOverrideIsRecursive(entry.first));
    }
}
static void viroDestroyTexture(int texture) {
    sTextures.erase(texture);
    sSourceTextures.erase(texture);
}
// sampler2D shader uniform. texture may be VIRO_INVALID_HANDLE (0) to clear it.
static void viroSetMaterialShaderUniformTexture(int material, std::string name, int texture) {
    setShaderUniformWithCopies(material, name, getTexture(texture));
}

// Create a cube texture from six RGBA8 faces (order: +X,-X,+Y,-Y,+Z,-Z), each
// width*height*4 bytes. Used for skybox backgrounds.
static int viroCreateTextureCubeRGBA(emscripten::val px, emscripten::val nx,
                                     emscripten::val py, emscripten::val ny,
                                     emscripten::val pz, emscripten::val nz,
                                     int width, int height) {
    auto toData = [](emscripten::val a) {
        std::vector<uint8_t> b = emscripten::convertJSArrayToNumberVector<uint8_t>(a);
        return std::make_shared<VROData>(b.data(), (int) b.size());
    };
    std::vector<std::shared_ptr<VROData>> faces = {
        toData(px), toData(nx), toData(py), toData(ny), toData(pz), toData(nz)
    };
    int h = sNextHandle++;
    sTextures[h] = std::make_shared<VROTexture>(
        VROTextureType::TextureCube, VROTextureFormat::RGBA8, VROTextureInternalFormat::RGBA8,
        true, VROMipmapMode::None, faces, width, height, std::vector<uint32_t>());
    return h;
}

// --- Lighting environment (IBL) ---

// mode is VROStereoMode's value (1 None, 2 LeftRight, 3 RightLeft, 4 TopBottom,
// 5 BottomTop). Call it before the texture goes on a material: the shader that
// shows one half of the image is picked when the material compiles.
static void viroSetTextureStereoMode(int texture, int mode) {
    if (mode < 1 || mode > 5) return;
    if (std::shared_ptr<VROTexture> t = getTexture(texture)) {
        t->setStereoMode((VROStereoMode) mode);
    }
}

// Load a radiance .hdr file (already written to the virtual FS at `path`) into a
// texture usable as an image-based lighting environment.
static int viroLoadRadianceHDRTexture(std::string path) {
    std::shared_ptr<VROTexture> tex = VROHDRLoader::loadRadianceHDRTexture(path);
    if (!tex) return 0;
    int h = sNextHandle++;
    sTextures[h] = tex;
    return h;
}

// Apply (or clear, if 0) the scene's IBL environment.
static void viroSetLightingEnvironment(int textureHandle) {
    if (!sScene) return;
    if (textureHandle == 0) {
        sScene->getRootNode()->setLightingEnvironment(nullptr);
    } else if (std::shared_ptr<VROTexture> tex = getTexture(textureHandle)) {
        sScene->getRootNode()->setLightingEnvironment(tex);
    }
}

// --- Background (skybox / 360) ---

static void viroSetBackgroundSphere(int texture) {
    if (sScene) {
        auto t = getTexture(texture);
        if (t) {
            sScene->getRootNode()->setBackgroundSphere(t);
            sScene->getRootNode()->useRootBackgroundDepth();
        }
    }
}
static void viroSetBackgroundCube(int texture) {
    if (sScene) {
        auto t = getTexture(texture);
        if (t) {
            sScene->getRootNode()->setBackgroundCube(t);
            sScene->getRootNode()->useRootBackgroundDepth();
        }
    }
}
static void viroSetBackgroundRotation(float x, float y, float z) {
    if (sScene) {
        VROQuaternion q(x, y, z);
        sScene->getRootNode()->setBackgroundRotation(q);
    }
}

// The portal whose background a node sets: the node itself when it is one,
// else its nearest portal ancestor, as native's getParentPortal(). The scene
// root is a portal, so outside any ViroPortalScene this is the scene's own.
static std::shared_ptr<VROPortal> backgroundPortal(int nodeHandle) {
    std::shared_ptr<VRONode> node = getNode(nodeHandle);
    if (!node) return nullptr;
    if (std::shared_ptr<VROPortal> portal = std::dynamic_pointer_cast<VROPortal>(node)) {
        return portal;
    }
    std::shared_ptr<VROPortal> parent = node->getParentPortal();
    return parent ? parent : (sScene ? sScene->getRootNode() : nullptr);
}
static void viroSetNodeBackgroundSphere(int node, int texture) {
    auto portal = backgroundPortal(node);
    auto t = getTexture(texture);
    if (portal && t) {
        portal->setBackgroundSphere(t);
        if (sScene && portal == sScene->getRootNode()) portal->useRootBackgroundDepth();
    }
}
static void viroSetNodeBackgroundCube(int node, int texture) {
    auto portal = backgroundPortal(node);
    auto t = getTexture(texture);
    if (portal && t) {
        portal->setBackgroundCube(t);
        if (sScene && portal == sScene->getRootNode()) portal->useRootBackgroundDepth();
    }
}
static void viroSetNodeBackgroundRotation(int node, float x, float y, float z) {
    if (auto portal = backgroundPortal(node)) portal->setBackgroundRotation(VROQuaternion(x, y, z));
}
// Native removes a 360 image's background when the image goes. removeBackground
// itself does not check that there is one.
static void viroRemoveNodeBackground(int node) {
    auto portal = backgroundPortal(node);
    if (portal && portal->getBackground()) portal->removeBackground();
}

// --- Particle emitter ---

// Attach a particle emitter to a node. The sprite is a quad (particleW×particleH)
// textured with textureHandle. spawnShape: 0 Box, 1 Sphere, 2 Point (shapeParams:
// Box=[w,h,l], Sphere=[r], Point=[]). velocity is a random range [min,max].
// Returns 1 on success, 0 on failure.
static int viroCreateParticleEmitter(int nodeHandle, int textureHandle,
                                     float particleW, float particleH,
                                     int maxParticles, int emitRateMin, int emitRateMax,
                                     int lifetimeMin, int lifetimeMax,
                                     int spawnShape, float sp0, float sp1, float sp2,
                                     float velMinX, float velMinY, float velMinZ,
                                     float velMaxX, float velMaxY, float velMaxZ) {
    if (!sScene) return 0;
    std::shared_ptr<VRONode> node = getNode(nodeHandle);
    if (!node) return 0;

    std::shared_ptr<VROSurface> surface = VROSurface::createSurface(particleW, particleH);
    std::shared_ptr<VROMaterial> mat = surface->getMaterials()[0];
    mat->setLightingModel(VROLightingModel::Constant);
    mat->setBlendMode(VROBlendMode::Add);
    mat->setWritesToDepthBuffer(false);
    if (std::shared_ptr<VROTexture> tex = getTexture(textureHandle)) {
        mat->getDiffuse().setTexture(tex);
    }

    std::shared_ptr<VROParticleEmitter> emitter =
        std::make_shared<VROParticleEmitter>(sScene->getDriver(), surface);
    emitter->setMaxParticles(maxParticles);
    emitter->setEmissionRatePerSecond({ emitRateMin, emitRateMax });
    emitter->setParticleLifeTime({ lifetimeMin, lifetimeMax });

    VROParticleSpawnVolume volume;
    switch (spawnShape) {
        case 0: volume.shape = VROParticleSpawnVolume::Shape::Box; volume.shapeParams = { sp0, sp1, sp2 }; break;
        case 1: volume.shape = VROParticleSpawnVolume::Shape::Sphere; volume.shapeParams = { sp0 }; break;
        default: volume.shape = VROParticleSpawnVolume::Shape::Point; volume.shapeParams = {}; break;
    }
    volume.spawnOnSurface = false;
    emitter->setParticleSpawnVolume(volume);

    emitter->setVelocityModifier(std::make_shared<VROParticleModifier>(
        VROVector3f(velMinX, velMinY, velMinZ), VROVector3f(velMaxX, velMaxY, velMaxZ)));

    emitter->setRun(true);
    node->setParticleEmitter(emitter);
    return 1;
}

// B8. Acceleration on a running emitter, as a [min, max] range like velocity.
// Set after creation rather than as six more arguments to an emitter factory
// that already takes seventeen.
static void viroSetParticleAcceleration(int nodeHandle,
                                        float minX, float minY, float minZ,
                                        float maxX, float maxY, float maxZ) {
    auto node = getNode(nodeHandle);
    if (!node) return;
    auto emitter = node->getParticleEmitter();
    if (!emitter) return;
    emitter->setAccelerationmodifier(std::make_shared<VROParticleModifier>(
        VROVector3f(minX, minY, minZ), VROVector3f(maxX, maxY, maxZ)));
}

// The appearance modifiers: how a particle's colour, opacity, scale and rotation
// change over its life. Without them a web emitter drew every particle at full
// opacity and one size until it expired, so smoke never thinned and a spark
// never shrank — the two things an author uses particles for.
//
// One entry point for all four because virocore models them identically: an
// initial [min, max] range to randomise from, a reference factor, and a list of
// intervals to interpolate towards. `intervals` arrives flattened at five floats
// each — startFactor, endFactor, then the target x/y/z — since embind has no
// cheap way to hand over an array of structs, and a trailing partial entry is
// dropped rather than read past.
//
//   which:  0 alpha (x only), 1 colour (rgb), 2 scale (xyz), 3 rotation (xyz radians)
//   factor: 0 time, 1 distance, 2 velocity
static void viroSetParticleModifier(int nodeHandle, int which,
                                    float minX, float minY, float minZ,
                                    float maxX, float maxY, float maxZ,
                                    int factor, emscripten::val intervals) {
    auto node = getNode(nodeHandle);
    if (!node) return;
    auto emitter = node->getParticleEmitter();
    if (!emitter) return;

    VROParticleModifier::VROModifierFactor referenceFactor;
    switch (factor) {
        case 1:  referenceFactor = VROParticleModifier::VROModifierFactor::Distance; break;
        case 2:  referenceFactor = VROParticleModifier::VROModifierFactor::Velocity; break;
        default: referenceFactor = VROParticleModifier::VROModifierFactor::Time; break;
    }

    std::vector<float> flat = emscripten::convertJSArrayToNumberVector<float>(intervals);
    std::vector<VROParticleModifier::VROModifierInterval> points;
    const size_t stride = 5;
    for (size_t i = 0; i + stride <= flat.size(); i += stride) {
        VROParticleModifier::VROModifierInterval point;
        point.startFactor = flat[i];
        point.endFactor = flat[i + 1];
        point.targetedValue = VROVector3f(flat[i + 2], flat[i + 3], flat[i + 4]);
        points.push_back(point);
    }

    auto modifier = std::make_shared<VROParticleModifier>(
        VROVector3f(minX, minY, minZ), VROVector3f(maxX, maxY, maxZ),
        referenceFactor, points);

    switch (which) {
        case 0: emitter->setAlphaModifier(modifier); break;
        case 1: emitter->setColorModifier(modifier); break;
        case 2: emitter->setScaleModifier(modifier); break;
        case 3: emitter->setRotationModifier(modifier); break;
        default: break;
    }
}

// Toggle a node's emitter run/pause state.
// The emitter settings native sets on every props update (VRTParticleEmitter
// updateEmitterState, updateSpawnModifier, updatePhysicsModifier). Every key is
// optional and an absent one leaves the emitter as it is:
//   delay, duration (ms), loop, fixedToEmitter, blendMode (a material blend
//   name), bloomThreshold (-1 off), emissionRatePerSecond, emissionRatePerMeter
//   and particleLifetime [min, max], maxParticles, velocity [min xyz, max xyz],
//   spawnVolume [shape, onSurface, ...params] (shape as viroCreateParticleEmitter),
//   bursts [factor (0 time, 1 distance), start, interval, min, max, cycles] per
//   burst, explosion [x, y, z, impulse, deceleration] (impulse < 0 clears it),
//   reset (true restarts the emission cycle and drops live particles).
static void viroConfigureParticleEmitter(int nodeHandle, emscripten::val c) {
    std::shared_ptr<VRONode> node = getNode(nodeHandle);
    std::shared_ptr<VROParticleEmitter> e = node ? node->getParticleEmitter() : nullptr;
    if (!e || c.isUndefined() || c.isNull()) return;
    auto has = [&](const char *key) {
        emscripten::val v = c[key];
        return !v.isUndefined() && !v.isNull();
    };
    auto floats = [&](const char *key) {
        return emscripten::convertJSArrayToNumberVector<float>(c[key]);
    };

    if (has("delay")) e->setDelay(c["delay"].as<double>());
    if (has("duration")) e->setDuration(c["duration"].as<double>());
    if (has("loop")) e->setLoop(c["loop"].as<bool>());
    if (has("fixedToEmitter")) e->setFixedToEmitter(c["fixedToEmitter"].as<bool>());
    if (has("blendMode")) {
        VROBlendMode mode = VROMaterial::getBlendModeFromString(c["blendMode"].as<std::string>());
        if (mode != VROBlendMode::None) e->setBlendMode(mode);
    }
    if (has("bloomThreshold")) e->setBloomThreshold(c["bloomThreshold"].as<float>());
    if (has("emissionRatePerSecond")) {
        std::vector<float> r = floats("emissionRatePerSecond");
        if (r.size() >= 2) e->setEmissionRatePerSecond({ (int) r[0], (int) r[1] });
    }
    if (has("particleLifetime")) {
        std::vector<float> r = floats("particleLifetime");
        if (r.size() >= 2) e->setParticleLifeTime({ (int) r[0], (int) r[1] });
    }
    if (has("maxParticles")) e->setMaxParticles(c["maxParticles"].as<int>());
    if (has("velocity")) {
        std::vector<float> v = floats("velocity");
        if (v.size() >= 6) {
            e->setVelocityModifier(std::make_shared<VROParticleModifier>(
                VROVector3f(v[0], v[1], v[2]), VROVector3f(v[3], v[4], v[5])));
        }
    }
    if (has("emissionRatePerMeter")) {
        std::vector<float> r = floats("emissionRatePerMeter");
        if (r.size() >= 2) e->setEmissionRatePerDistance({ (int) r[0], (int) r[1] });
    }
    if (has("spawnVolume")) {
        std::vector<float> v = floats("spawnVolume");
        if (v.size() >= 2) {
            VROParticleSpawnVolume volume;
            switch ((int) v[0]) {
                case 0: volume.shape = VROParticleSpawnVolume::Shape::Box; break;
                case 1: volume.shape = VROParticleSpawnVolume::Shape::Sphere; break;
                default: volume.shape = VROParticleSpawnVolume::Shape::Point; break;
            }
            volume.spawnOnSurface = v[1] != 0;
            volume.shapeParams.assign(v.begin() + 2, v.end());
            e->setParticleSpawnVolume(volume);
        }
    }
    if (has("bursts")) {
        std::vector<float> b = floats("bursts");
        std::vector<VROParticleEmitter::VROParticleBurst> bursts;
        for (size_t i = 0; i + 5 < b.size(); i += 6) {
            VROParticleEmitter::VROParticleBurst burst;
            burst.referenceFactor = b[i] == 1 ? VROParticleModifier::VROModifierFactor::Distance
                                              : VROParticleModifier::VROModifierFactor::Time;
            burst.referenceValueStart = b[i + 1];
            burst.referenceValueInterval = b[i + 2];
            burst.numberOfParticles = { (int) b[i + 3], (int) b[i + 4] };
            burst.cycles = b[i + 5] > 0 ? (int) b[i + 5] : 1;
            bursts.push_back(burst);
        }
        e->setParticleBursts(bursts);
    }
    if (has("explosion")) {
        std::vector<float> x = floats("explosion");
        if (x.size() >= 5 && x[3] >= 0) {
            e->setInitialExplosion({ x[0], x[1], x[2] }, x[3], x[4]);
        } else {
            e->setInitialExplosion({ 0, 0, 0 }, -1);
        }
    }
    if (has("reset")) e->resetEmissionCycle(c["reset"].as<bool>());
}

static void viroSetParticleEmitterRun(int nodeHandle, bool run) {
    std::shared_ptr<VRONode> node = getNode(nodeHandle);
    if (node && node->getParticleEmitter()) {
        node->getParticleEmitter()->setRun(run);
    }
}

// --- Portals ---
// A portal scene (VROPortal) holds content seen through an entrance frame
// (VROPortalFrame). Both are VRONodes, so parenting uses the normal node API;
// these just create the right subclass and wire the entrance.

static int viroCreatePortalScene() {
    int h = sNextHandle++;
    sNodes[h] = std::make_shared<VROPortal>();
    return h;
}
static int viroCreatePortalFrame() {
    int h = sNextHandle++;
    sNodes[h] = std::make_shared<VROPortalFrame>();
    return h;
}
static void viroSetPortalEntrance(int portalScene, int frame) {
    std::shared_ptr<VROPortal> scene = std::dynamic_pointer_cast<VROPortal>(getNode(portalScene));
    std::shared_ptr<VROPortalFrame> f = std::dynamic_pointer_cast<VROPortalFrame>(getNode(frame));
    if (scene && f) {
        scene->setPortalEntrance(f);
    }
}
static void viroSetPortalPassable(int portalScene, bool passable) {
    std::shared_ptr<VROPortal> scene = std::dynamic_pointer_cast<VROPortal>(getNode(portalScene));
    if (scene) {
        scene->setPassable(passable);
    }
}

/** Reports a portal crossing to JS as (portal scene handle, entered). */
static emscripten::val sPortalCallback = emscripten::val::undefined();
static void viroSetPortalCallback(emscripten::val cb) {
    sPortalCallback = cb;
}

class WebPortalDelegate : public VROPortalDelegate {
public:
    explicit WebPortalDelegate(int handle) : _handle(handle) {}
    void onPortalEnter() override { emit(true); }
    void onPortalExit() override { emit(false); }
private:
    void emit(bool entered) {
        if (sPortalCallback.isUndefined() || sPortalCallback.isNull()) {
            return;
        }
        sPortalCallback(_handle, entered);
    }
    int _handle;
};

// VROPortal holds its delegate weakly, so the strong reference lives here.
static std::unordered_map<int, std::shared_ptr<WebPortalDelegate>> sPortalDelegates;

static void viroErasePortalDelegate(int node) {
    sPortalDelegates.erase(node);
}

static void viroSetPortalEventsEnabled(int portalScene, bool enabled) {
    std::shared_ptr<VROPortal> scene = std::dynamic_pointer_cast<VROPortal>(getNode(portalScene));
    if (!scene) return;
    if (!enabled) {
        scene->setPortalDelegate(nullptr);
        sPortalDelegates.erase(portalScene);
        return;
    }
    auto delegate = std::make_shared<WebPortalDelegate>(portalScene);
    sPortalDelegates[portalScene] = delegate;
    scene->setPortalDelegate(delegate);
}

// --- Lights ---

static std::unordered_map<int, std::shared_ptr<VROLight>> sLights;
static std::shared_ptr<VROLight> getLight(int h) {
    auto it = sLights.find(h);
    return it == sLights.end() ? nullptr : it->second;
}

// type: 0=Ambient, 1=Directional, 2=Omni, 3=Spot
static int viroCreateLight(int type) {
    VROLightType lt = VROLightType::Ambient;
    switch (type) {
        case 1: lt = VROLightType::Directional; break;
        case 2: lt = VROLightType::Omni; break;
        case 3: lt = VROLightType::Spot; break;
        default: lt = VROLightType::Ambient; break;
    }
    int h = sNextHandle++;
    sLights[h] = std::make_shared<VROLight>(lt);
    return h;
}
static void viroSetLightColor(int light, float r, float g, float b) {
    if (auto l = getLight(light)) l->setColor({r, g, b});
}
static void viroSetLightIntensity(int light, float intensity) {
    if (auto l = getLight(light)) l->setIntensity(intensity);
}
static void viroSetLightTemperature(int light, float temperature) {
    if (auto l = getLight(light)) l->setTemperature(temperature);
}
static void viroSetLightDirection(int light, float x, float y, float z) {
    if (auto l = getLight(light)) l->setDirection({x, y, z});
}
static void viroSetLightPosition(int light, float x, float y, float z) {
    if (auto l = getLight(light)) l->setPosition({x, y, z});
}
static void viroSetLightAttenuation(int light, float start, float end) {
    if (auto l = getLight(light)) {
        l->setAttenuationStartDistance(start);
        l->setAttenuationEndDistance(end);
    }
}
static void viroSetLightSpotAngles(int light, float inner, float outer) {
    if (auto l = getLight(light)) {
        l->setSpotInnerAngle(inner);
        l->setSpotOuterAngle(outer);
    }
}
// B4. The light half of masking. Pairs with the node's lightReceivingBitMask:
// a light only lights a node where the two masks intersect.
static void viroSetLightInfluenceBitMask(int light, int mask) {
    if (auto l = getLight(light)) l->setInfluenceBitMask(mask);
}

// B5. Shadow tuning. `castsShadow` alone decides whether a light casts; these
// decide whether the result is usable — a map too small or a bias too low is
// the difference between a shadow and a field of acne.
//
// shadowOrthographicPosition has no setter here: native sets it as the light's
// position (viroSetLightPosition), which the shadow pass reads.
static void viroSetLightShadowOpacity(int light, float opacity) {
    if (auto l = getLight(light)) l->setShadowOpacity(opacity);
}
static void viroSetLightShadowMapSize(int light, int size) {
    if (auto l = getLight(light)) l->setShadowMapSize(size);
}
static void viroSetLightShadowBias(int light, float bias) {
    if (auto l = getLight(light)) l->setShadowBias(bias);
}
static void viroSetLightShadowNearZ(int light, float nearZ) {
    if (auto l = getLight(light)) l->setShadowNearZ(nearZ);
}
static void viroSetLightShadowFarZ(int light, float farZ) {
    if (auto l = getLight(light)) l->setShadowFarZ(farZ);
}
static void viroSetLightShadowOrthographicSize(int light, float size) {
    if (auto l = getLight(light)) l->setShadowOrthographicSize(size);
}

static void viroSetLightCastsShadow(int light, bool castsShadow) {
    if (auto l = getLight(light)) l->setCastsShadow(castsShadow);
}
static void viroAddLightToNode(int node, int light) {
    auto n = getNode(node);
    auto l = getLight(light);
    if (n && l) n->addLight(l);
}
static void viroRemoveLightFromNode(int node, int light) {
    auto n = getNode(node);
    auto l = getLight(light);
    if (n && l) n->removeLight(l);
}
static void viroDestroyLight(int light) {
    sLights.erase(light);
}

// --- Camera ---

static void viroSetNodeCamera(int node) {
    if (auto n = getNode(node)) n->setCamera(std::make_shared<VRONodeCamera>());
}
static void viroSetActiveCameraNode(int node) {
    if (sScene) sScene->setActiveCameraNode(getNode(node));
}

// type: 0=perspective, 1=orthographic. VRORenderer::computeProjection reads these
// off the point-of-view camera, so the whole effect is in the two setters below.
static void viroSetCameraProjection(int node, int type) {
    auto n = getNode(node);
    if (!n || !n->getCamera()) {
        return;
    }
    n->getCamera()->setProjectionType(type == 1 ? VROCameraProjectionType::Orthographic
                                               : VROCameraProjectionType::Perspective);
}

// The full vertical height in world units; the width follows from the viewport
// aspect ratio, so only the height is set here.
static void viroSetCameraOrthographicScale(int node, float scale) {
    auto n = getNode(node);
    if (!n || !n->getCamera()) {
        return;
    }
    n->getCamera()->setOrthographicHeight(scale);
}

// Degrees across the viewport's longer side; 0 returns to the renderer's default.
static void viroSetCameraFieldOfView(int node, float degrees) {
    auto n = getNode(node);
    if (!n || !n->getCamera()) {
        return;
    }
    n->getCamera()->setFieldOfViewY(degrees);
}

// --- Model loading (GLB / glTF / VRX / OBJ) ---

// cb(nodeHandle, success). Registered by the bridge to know when a load finishes.
static emscripten::val sModelLoadCallback = emscripten::val::undefined();
static void viroSetModelLoadCallback(emscripten::val callback) {
    sModelLoadCallback = callback;
}

// Loads a model at `path` (already written to the emscripten virtual FS by JS)
// into the node. format: 0=GLB, 1=glTF, 2=VRX, 3=OBJ. Self-contained assets
// (GLB/VRX) need only the single file; the VRX loader handles gzip.
//
// OBJ is the exception: it names a .mtl, which in turn names textures, and both
// are resolved against the *directory* of `path` — VROOBJLoader takes everything
// before the last '/' and tinyobj joins that with the referenced name. So the JS
// side writes an OBJ and its companions into a directory of their own. A flat
// layout at the FS root happens to resolve too (an empty base yields "/tex.png"
// for textures and a CWD-relative open for the .mtl), but then two models that
// both reference "wood.png" overwrite each other.
static void viroLoadModel(int nodeHandle, std::string path, int format) {
    auto node = getNode(nodeHandle);
    if (!node || !sScene) {
        return;
    }
    std::shared_ptr<VRODriver> driver = sScene->getDriver();

    auto onFinish = [nodeHandle](std::shared_ptr<VRONode> node, bool success) {
        if (!sModelLoadCallback.isUndefined() && !sModelLoadCallback.isNull()) {
            sModelLoadCallback(nodeHandle, success);
        }
    };

    if (format == 3) {
        VROOBJLoader::loadOBJFromResource(path, VROResourceType::LocalFile, node, driver, onFinish);
    } else if (format == 2) {
        VROFBXLoader::loadFBXFromResource(path, VROResourceType::LocalFile, node, driver, onFinish);
    } else {
        bool isBinary = (format == 0); // 0=GLB binary, 1=glTF text
        VROGLTFLoader::loadGLTFFromResource(path, {}, VROResourceType::LocalFile, node,
                                            isBinary, driver, onFinish);
    }
}

// --- Animations (skeletal/keyframe animations embedded in loaded models) ---

// cb(nodeHandle, eventType): 0 = start, 1 = finish.
static emscripten::val sAnimationCallback = emscripten::val::undefined();
static void viroSetAnimationCallback(emscripten::val cb) {
    sAnimationCallback = cb;
}
static void emitAnim(int nodeHandle, int eventType) {
    if (!sAnimationCallback.isUndefined() && !sAnimationCallback.isNull()) {
        sAnimationCallback(nodeHandle, eventType);
    }
}

static void runAnim(int nodeHandle, std::shared_ptr<WebAnimState> state) {
    std::weak_ptr<WebAnimState> weak = state;
    state->anim->execute(state->node, [nodeHandle, weak]() {
        auto s = weak.lock();
        if (!s) return;
        // Only continue if this is still the node's active animation.
        auto it = sNodeAnimations.find(nodeHandle);
        if (it == sNodeAnimations.end() || it->second != s) return;
        if (s->loop) {
            runAnim(nodeHandle, s);
        } else {
            sNodeAnimations.erase(nodeHandle);
            emitAnim(nodeHandle, 1);
        }
    });
}

// Returns the model's animation names (recursive) as a JS array of strings.
static emscripten::val viroGetAnimationKeys(int nodeHandle) {
    emscripten::val result = emscripten::val::array();
    auto node = getNode(nodeHandle);
    if (!node) return result;
    std::set<std::string> keys = node->getAnimationKeys(true);
    int i = 0;
    for (const std::string &k : keys) {
        result.set(i++, emscripten::val(k));
    }
    return result;
}

static void viroStartAnimation(int nodeHandle, std::string name, bool loop) {
    auto node = getNode(nodeHandle);
    if (!node) return;
    std::shared_ptr<VROExecutableAnimation> anim = node->getAnimation(name, true);
    if (!anim) {
        pinfo("VROSceneWeb: no animation named [%s] on node %d", name.c_str(), nodeHandle);
        return;
    }
    auto state = std::make_shared<WebAnimState>();
    state->anim = anim->copy(); // copy so per-run tweaks don't mutate the original
    state->node = node;
    state->loop = loop;
    sNodeAnimations[nodeHandle] = state;
    emitAnim(nodeHandle, 0);
    runAnim(nodeHandle, state);
}
// The declarative passes each node has committed (viroCommitAnimation) and not
// yet finished, so the three calls below reach them as well as a model's own
// animation, as native's VRTManagedAnimation pauses either kind. A node can run
// several at once (a parallel chain); a looping one never finishes and is held
// until stopped.
struct WebNodeTransaction {
    std::shared_ptr<VROTransaction> transaction;
    bool paused;
};
static std::unordered_map<int, std::vector<WebNodeTransaction>> sNodeTransactions;
static int sOpenTransactionNode = 0;

static bool transactionFinished(const WebNodeTransaction &entry) {
    return entry.transaction->getT() >= 1.0 - kEpsilon;
}

static void viroPauseAnimation(int nodeHandle) {
    auto it = sNodeAnimations.find(nodeHandle);
    if (it != sNodeAnimations.end()) it->second->anim->pause();
    auto t = sNodeTransactions.find(nodeHandle);
    if (t == sNodeTransactions.end()) return;
    for (WebNodeTransaction &entry : t->second) {
        if (!entry.paused && !transactionFinished(entry)) {
            VROTransaction::pause(entry.transaction);
            entry.paused = true;
        }
    }
}
static void viroResumeAnimation(int nodeHandle) {
    auto it = sNodeAnimations.find(nodeHandle);
    if (it != sNodeAnimations.end()) it->second->anim->resume();
    auto t = sNodeTransactions.find(nodeHandle);
    if (t == sNodeTransactions.end()) return;
    for (WebNodeTransaction &entry : t->second) {
        if (entry.paused) {
            VROTransaction::resume(entry.transaction);
            entry.paused = false;
        }
    }
}
static void viroStopAnimation(int nodeHandle, bool jumpToEnd) {
    auto it = sNodeAnimations.find(nodeHandle);
    if (it != sNodeAnimations.end()) {
        it->second->anim->terminate(jumpToEnd);
        sNodeAnimations.erase(it);
    }
    auto t = sNodeTransactions.find(nodeHandle);
    if (t == sNodeTransactions.end()) return;
    for (WebNodeTransaction &entry : t->second) {
        if (!transactionFinished(entry)) VROTransaction::terminate(entry.transaction, jumpToEnd);
    }
    sNodeTransactions.erase(t);
}

// Its presence is what tells the bridge the three calls above reach declarative passes.
static bool viroCanPauseDeclarativeAnimations() {
    return true;
}

// --- Declarative animations (ViroAnimations: transform/opacity via transaction) ---
//
// The bridge wraps node property setters between begin/commit; the renderer
// interpolates from the current values to the new ones over `duration`. Reuses
// the existing viroSetNode* setters so any animatable property works.

// easing: 0=Linear,1=EaseIn,2=EaseOut,3=EaseInEaseOut,4=Bounce,5=PowerDecel
static VROTimingFunctionType easingValue(int easing) {
    switch (easing) {
        case 1: return VROTimingFunctionType::EaseIn;
        case 2: return VROTimingFunctionType::EaseOut;
        case 3: return VROTimingFunctionType::EaseInEaseOut;
        case 4: return VROTimingFunctionType::Bounce;
        case 5: return VROTimingFunctionType::PowerDecel;
        default: return VROTimingFunctionType::Linear;
    }
}

static void viroBeginAnimation(int nodeHandle, float duration, float delay, bool loop, int easing) {
    sOpenTransactionNode = nodeHandle;
    VROTransaction::begin();
    VROTransaction::setAnimationDuration(duration);
    if (delay > 0) {
        VROTransaction::setAnimationDelay(delay);
    }
    VROTransaction::setAnimationLoop(loop);
    VROTransaction::setTimingFunction(easingValue(easing));
    VROTransaction::setFinishCallback([nodeHandle](bool terminate) {
        if (!terminate) emitAnim(nodeHandle, 1);
    });
}
static void viroCommitAnimation() {
    std::shared_ptr<VROTransaction> transaction = VROTransaction::commit();
    if (sOpenTransactionNode) {
        std::vector<WebNodeTransaction> &held = sNodeTransactions[sOpenTransactionNode];
        held.erase(std::remove_if(held.begin(), held.end(), transactionFinished), held.end());
        held.push_back({ transaction, false });
    }
    sOpenTransactionNode = 0;
}

#pragma mark - AR

// Switch the scene into AR mode. After this, drawFrame() drives the camera from
// the pose injected via viroARSetPose and draws the camera background.
static void viroInitAR() {
    if (sScene) sScene->initAR();
}

// Hide/show the demo floor. In AR (camera passthrough) the big grey floor
// otherwise fills the view and hides the feed — move it far away to hide it.
static void viroSetFloorVisible(bool visible) {
    if (sScene) sScene->setFloorVisible(visible);
}

// Inject a camera pose from JS (slam-wasm), already converted to virocore's
// Y-up/GL convention. Rotation as a quaternion (x,y,z,w); position in meters.
// trackingState: 1 = Unavailable, 2 = Limited, 3 = Normal.
static void viroARSetPose(float qx, float qy, float qz, float qw,
                          float px, float py, float pz, int trackingState) {
    if (!sScene) return;
    std::shared_ptr<VROARSessionWeb> session = sScene->getARSession();
    if (!session) return;

    VROMatrix4f rotation = VROQuaternion(qx, qy, qz, qw).getMatrix();
    VROARTrackingState state = VROARTrackingState::Normal;
    switch (trackingState) {
        case 1: state = VROARTrackingState::Unavailable; break;
        case 2: state = VROARTrackingState::Limited; break;
        default: state = VROARTrackingState::Normal; break;
    }
    session->setPose(rotation, VROVector3f(px, py, pz), state);
}

// Set the live camera feed texture (a handle from viroCreateTextureRGBA that JS
// re-uploads each frame from the <video> element).
static void viroARSetCameraBackground(int textureHandle) {
    if (!sScene) return;
    std::shared_ptr<VROARSessionWeb> session = sScene->getARSession();
    if (!session) return;
    session->setCameraBackground(getTexture(textureHandle));
}

// Report the camera image dimensions (used for projection/intrinsics).
static void viroARSetCameraImageSize(float width, float height) {
    if (!sScene) return;
    std::shared_ptr<VROARSessionWeb> session = sScene->getARSession();
    if (session) session->setCameraImageSize(width, height);
}

// The tracker's feature points, world space (Y-up), as a flat x,y,z array, and
// their ids (same order; may be empty). They ride on every frame until replaced,
// which is what ViroARScene's onARPointCloudUpdate and displayPointCloud read.
static void viroARSetPointCloud(emscripten::val xyz, emscripten::val ids) {
    if (!sScene) return;
    std::shared_ptr<VROARSessionWeb> session = sScene->getARSession();
    if (!session) return;
    std::vector<float> flat = emscripten::convertJSArrayToNumberVector<float>(xyz);
    std::vector<double> idv = emscripten::convertJSArrayToNumberVector<double>(ids);
    std::vector<VROVector4f> points;
    points.reserve(flat.size() / 3);
    for (size_t i = 0; i + 2 < flat.size(); i += 3) {
        // The 4th component is ARCore's confidence; the web tracker has none.
        points.emplace_back(flat[i], flat[i + 1], flat[i + 2], 1.0f);
    }
    std::vector<uint64_t> identifiers;
    identifiers.reserve(idv.size());
    for (double d : idv) identifiers.push_back(static_cast<uint64_t>(d));
    session->setPointCloud(std::move(points), std::move(identifiers));
}

// displayPointCloud: draw the feature points as particles. textureHandle < 0
// keeps the default dot; sx/sy/sz is each particle's world size.
static void viroARDisplayPointCloud(bool display, int textureHandle,
                                    float sx, float sy, float sz, int maxPoints) {
    if (!sScene) return;
    sScene->setPointCloudDisplay(display, textureHandle >= 0 ? getTexture(textureHandle) : nullptr,
                                 VROVector3f(sx, sy, sz), maxPoints);
}

// The camera's real intrinsics. Prefer this over viroARSetCameraImageSize
// wherever the host knows them: without them the frustum is a fixed 60-degree
// vertical field of view, and 3-D content is then projected through a different
// camera from the one that produced the background image.
static void viroARSetCameraIntrinsics(float fx, float fy, float cx, float cy,
                                      float width, float height) {
    if (!sScene) return;
    std::shared_ptr<VROARSessionWeb> session = sScene->getARSession();
    if (session) session->setCameraIntrinsics(fx, fy, cx, cy, width, height);
}

// Tear the scene down completely: cancel the main loop, release every handle
// the C API issued, and destroy the GL context. Without this a JS-side unmount
// (or a second initViroScene) leaks the scene, the loop keeps running against
// dead state, and all handle tables keep their stale entries.
static void destroyViroScene() {
    // Handles reference scene-owned objects; drop them while the scene is
    // still alive so destructors run against a valid graph.
    sNodes.clear();
    sGeometries.clear();
    sMaterials.clear();
    sShaderOverrideBaselines.clear();
    sBillboards.clear();
    sNodeAnimations.clear();
    sNodeDelegates.clear();
    sPhysicsBodies.clear();
    sPhysicsDelegates.clear();
    sLights.clear();
    sTextures.clear();
    sNextHandle = 1;
    sRootHandle = 0;
    sPhysicsEnabled = false;
    sEventCallback = emscripten::val::undefined();
    sCollisionCallback = emscripten::val::undefined();
    sModelLoadCallback = emscripten::val::undefined();
    sAnimationCallback = emscripten::val::undefined();

    sScene.reset();
}

EMSCRIPTEN_BINDINGS(viro_web) {
    emscripten::function("initViroScene", &initViroScene);
    emscripten::function("destroyViroScene", &destroyViroScene);
    emscripten::function("setViroSceneSize", &setViroSceneSize);
    emscripten::function("viroSetHDREnabled", &viroSetHDREnabled);
    emscripten::function("viroSetBloomEnabled", &viroSetBloomEnabled);
    emscripten::function("viroSetPBREnabled", &viroSetPBREnabled);
    emscripten::function("viroSetShadowsEnabled", &viroSetShadowsEnabled);
    emscripten::function("viroSetToneMappingEnabled", &viroSetToneMappingEnabled);
    emscripten::function("viroSetPostProcessEffects", &viroSetPostProcessEffects);
    emscripten::function("viroGetBuildId", &viroGetBuildId);

    // Physics
    emscripten::function("viroSetPhysicsWorld", &viroSetPhysicsWorld);
    emscripten::function("viroSetPhysicsBody", &viroSetPhysicsBody);
    emscripten::function("viroSetPhysicsBodyProperties", &viroSetPhysicsBodyProperties);
    emscripten::function("viroSetPhysicsVelocity", &viroSetPhysicsVelocity);
    emscripten::function("viroApplyPhysicsImpulse", &viroApplyPhysicsImpulse);
    emscripten::function("viroApplyPhysicsTorque", &viroApplyPhysicsTorque);
    emscripten::function("viroSetPhysicsForces", &viroSetPhysicsForces);
    emscripten::function("viroFindCollisionsWithRay", &viroFindCollisionsWithRay);
    emscripten::function("viroFindCollisionsWithShape", &viroFindCollisionsWithShape);
    emscripten::function("viroSetPhysicsDebugDraw", &viroSetPhysicsDebugDraw);
    emscripten::function("viroClearPhysicsBody", &viroClearPhysicsBody);
    emscripten::function("viroSetCollisionCallback", &viroSetCollisionCallback);
    emscripten::function("viroOnTouch", &viroOnTouch);
    emscripten::function("viroStopMainLoop", &viroStopMainLoop);
    emscripten::function("viroSetMaxFrameRate", &viroSetMaxFrameRate);
    // Two overloads, told apart by embind by argument count: (state, scale, x, y)
    // hit-tests at the two fingers' midpoint (viro-web-renderer 1.4.0); the
    // older (scale, state) form pinches whatever is already hit.
    emscripten::function("viroOnPinch", emscripten::select_overload<void(int, float, float, float)>(&viroOnPinch));
    emscripten::function("viroOnPinch", emscripten::select_overload<void(float, int)>(&viroOnPinch));
    emscripten::function("viroOnScroll", &viroOnScroll);
    emscripten::function("viroSetReticleVisible", &viroSetReticleVisible);
    emscripten::function("viroOnPointerHover", &viroOnPointerHover);
    emscripten::function("viroOnRotate", &viroOnRotate);
    emscripten::function("viroBuildDemoCube", &viroBuildDemoCube);

    // Scene graph C API (handle-based)
    emscripten::function("viroCreateNode", &viroCreateNode);
    emscripten::function("viroGetRootNode", &viroGetRootNode);
    emscripten::function("viroSetNodePosition", &viroSetNodePosition);
    emscripten::function("viroSetNodeRotation", &viroSetNodeRotation);
    emscripten::function("viroSetNodeScale", &viroSetNodeScale);
    emscripten::function("viroSetNodeOpacity", &viroSetNodeOpacity);
    emscripten::function("viroSetNodeVisible", &viroSetNodeVisible);
    emscripten::function("viroSetNodeSelectable", &viroSetNodeSelectable);
    emscripten::function("viroSetNodeRotationPivot", &viroSetNodeRotationPivot);
    emscripten::function("viroSetNodeScalePivot", &viroSetNodeScalePivot);
    emscripten::function("viroSetNodeHighAccuracyEvents", &viroSetNodeHighAccuracyEvents);
    emscripten::function("viroSetNodeGeometry", &viroSetNodeGeometry);
    emscripten::function("viroAddChildNode", &viroAddChildNode);
    emscripten::function("viroRemoveNodeFromParent", &viroRemoveNodeFromParent);
    emscripten::function("viroDestroyNode", &viroDestroyNode);
    emscripten::function("viroSetNodeRenderingOrder", &viroSetNodeRenderingOrder);
    emscripten::function("viroSetNodeLightReceivingBitMask", &viroSetNodeLightReceivingBitMask);
    emscripten::function("viroSetNodeShadowCastingBitMask", &viroSetNodeShadowCastingBitMask);
    emscripten::function("viroSetNodeBillboard", &viroSetNodeBillboard);
    emscripten::function("viroGetNodeWorldPosition", &viroGetNodeWorldPosition);
    emscripten::function("viroGetNodeWorldTransform", &viroGetNodeWorldTransform);
    emscripten::function("viroGetNodeBoundingBox", &viroGetNodeBoundingBox);
    emscripten::function("viroSetNodeTimeToFuse", &viroSetNodeTimeToFuse);
    emscripten::function("viroSetControllerEventEnabled", &viroSetControllerEventEnabled);
    emscripten::function("viroSetMorphTargetWeight", &viroSetMorphTargetWeight);
    emscripten::function("viroGetMorphTargetKeys", &viroGetMorphTargetKeys);
    emscripten::function("viroSetMorphMode", &viroSetMorphMode);

    emscripten::function("viroCreateBox", &viroCreateBox);
    emscripten::function("viroCreateSphere", &viroCreateSphere);
    emscripten::function("viroCreateSphereEx", &viroCreateSphereEx);
    emscripten::function("viroCreateSurface", &viroCreateSurface);
    emscripten::function("viroCreateSurfaceUV", &viroCreateSurfaceUV);
    emscripten::function("viroCreateText", &viroCreateText);
    emscripten::function("viroCreateStyledText", &viroCreateStyledText);
    emscripten::function("viroTextFaceFile", &viroTextFaceFile);
    emscripten::function("viroCreatePolyline", &viroCreatePolyline);
    emscripten::function("viroCreatePolygon", &viroCreatePolygon);
    emscripten::function("viroCreatePolygonEx", &viroCreatePolygonEx);
    emscripten::function("viroCreateGeometry", &viroCreateGeometry);
    emscripten::function("viroSetGeometryMaterial", &viroSetGeometryMaterial);
    emscripten::function("viroSetGeometryMaterials", &viroSetGeometryMaterials);
    emscripten::function("viroCreateGeometrySubmeshes", &viroCreateGeometrySubmeshes);
    emscripten::function("viroDestroyGeometry", &viroDestroyGeometry);

    emscripten::function("viroCreateMaterial", &viroCreateMaterial);
    emscripten::function("viroSetMaterialDiffuseColor", &viroSetMaterialDiffuseColor);
    emscripten::function("viroSetMaterialEmissionColor", &viroSetMaterialEmissionColor);
    emscripten::function("viroSetMaterialLightingModel", &viroSetMaterialLightingModel);
    emscripten::function("viroDestroyMaterial", &viroDestroyMaterial);
    emscripten::function("viroSetMaterialShininess", &viroSetMaterialShininess);
    emscripten::function("viroSetMaterialFresnelExponent", &viroSetMaterialFresnelExponent);
    emscripten::function("viroSetMaterialRoughness", &viroSetMaterialRoughness);
    emscripten::function("viroSetMaterialMetalness", &viroSetMaterialMetalness);
    emscripten::function("viroSetMaterialDiffuseIntensity", &viroSetMaterialDiffuseIntensity);
    emscripten::function("viroSetMaterialCullMode", &viroSetMaterialCullMode);
    emscripten::function("viroSetMaterialBlendMode", &viroSetMaterialBlendMode);
    emscripten::function("viroSetMaterialWritesToDepthBuffer", &viroSetMaterialWritesToDepthBuffer);
    emscripten::function("viroSetMaterialReadsFromDepthBuffer", &viroSetMaterialReadsFromDepthBuffer);
    emscripten::function("viroSetMaterialTransparency", &viroSetMaterialTransparency);
    emscripten::function("viroSetMaterialBloomThreshold", &viroSetMaterialBloomThreshold);
    emscripten::function("viroSetMaterialColorWriteMask", &viroSetMaterialColorWriteMask);
    emscripten::function("viroSetMaterialChromaKey", &viroSetMaterialChromaKey);
    emscripten::function("viroAddMaterialShaderModifier", &viroAddMaterialShaderModifier);
    emscripten::function("viroRemoveAllMaterialShaderModifiers", &viroRemoveAllMaterialShaderModifiers);
    emscripten::function("viroSetMaterialShaderUniformFloat", &viroSetMaterialShaderUniformFloat);
    emscripten::function("viroSetMaterialShaderUniformVec2", &viroSetMaterialShaderUniformVec2);
    emscripten::function("viroSetMaterialShaderUniformVec3", &viroSetMaterialShaderUniformVec3);
    emscripten::function("viroSetMaterialShaderUniformVec4", &viroSetMaterialShaderUniformVec4);
    emscripten::function("viroSetMaterialShaderUniformMat4", &viroSetMaterialShaderUniformMat4);
    emscripten::function("viroApplyShaderOverride", &viroApplyShaderOverride);
    emscripten::function("viroSetShaderOverrides", &viroSetShaderOverrides);

    emscripten::function("viroCreateTextureRGBA", &viroCreateTextureRGBA);
    emscripten::function("viroSetTextureStereoMode", &viroSetTextureStereoMode);
    emscripten::function("viroSetTextureWrap", &viroSetTextureWrap);
    emscripten::function("viroSetTextureFilter", &viroSetTextureFilter);
    emscripten::function("viroSetMaterialTexture", &viroSetMaterialTexture);
    emscripten::function("viroDestroyTexture", &viroDestroyTexture);
    emscripten::function("viroCreateSourceTexture", &viroCreateSourceTexture);
    emscripten::function("viroUpdateTextureFromSource", &viroUpdateTextureFromSource);
    emscripten::function("viroUpdateTextureFromYuv", &viroUpdateTextureFromYuv);
    emscripten::function("viroSetSourceTextureRotation", &viroSetSourceTextureRotation);
    emscripten::function("viroSetMaterialShaderUniformTexture", &viroSetMaterialShaderUniformTexture);
    emscripten::function("viroCreateTextureCubeRGBA", &viroCreateTextureCubeRGBA);
    emscripten::function("viroLoadRadianceHDRTexture", &viroLoadRadianceHDRTexture);
    emscripten::function("viroSetLightingEnvironment", &viroSetLightingEnvironment);
    emscripten::function("viroSetBackgroundSphere", &viroSetBackgroundSphere);
    emscripten::function("viroSetBackgroundCube", &viroSetBackgroundCube);
    emscripten::function("viroSetBackgroundRotation", &viroSetBackgroundRotation);
    emscripten::function("viroSetNodeBackgroundSphere", &viroSetNodeBackgroundSphere);
    emscripten::function("viroSetNodeBackgroundCube", &viroSetNodeBackgroundCube);
    emscripten::function("viroSetNodeBackgroundRotation", &viroSetNodeBackgroundRotation);
    emscripten::function("viroRemoveNodeBackground", &viroRemoveNodeBackground);
    emscripten::function("viroCreateParticleEmitter", &viroCreateParticleEmitter);
    emscripten::function("viroSetParticleEmitterRun", &viroSetParticleEmitterRun);
    emscripten::function("viroConfigureParticleEmitter", &viroConfigureParticleEmitter);
    emscripten::function("viroSetParticleAcceleration", &viroSetParticleAcceleration);
    emscripten::function("viroSetParticleModifier", &viroSetParticleModifier);
    emscripten::function("viroCreatePortalScene", &viroCreatePortalScene);
    emscripten::function("viroCreatePortalFrame", &viroCreatePortalFrame);
    emscripten::function("viroSetPortalEntrance", &viroSetPortalEntrance);
    emscripten::function("viroSetPortalPassable", &viroSetPortalPassable);
    emscripten::function("viroSetPortalCallback", &viroSetPortalCallback);
    emscripten::function("viroSetPortalEventsEnabled", &viroSetPortalEventsEnabled);

    emscripten::function("viroSetEventCallback", &viroSetEventCallback);
    emscripten::function("viroSetNodeEventEnabled", &viroSetNodeEventEnabled);
    emscripten::function("viroSetNodeDragConfig", &viroSetNodeDragConfig);

    emscripten::function("viroCreateLight", &viroCreateLight);
    emscripten::function("viroSetLightColor", &viroSetLightColor);
    emscripten::function("viroSetLightIntensity", &viroSetLightIntensity);
    emscripten::function("viroSetLightTemperature", &viroSetLightTemperature);
    emscripten::function("viroSetLightDirection", &viroSetLightDirection);
    emscripten::function("viroSetLightPosition", &viroSetLightPosition);
    emscripten::function("viroSetLightAttenuation", &viroSetLightAttenuation);
    emscripten::function("viroSetLightSpotAngles", &viroSetLightSpotAngles);
    emscripten::function("viroSetLightCastsShadow", &viroSetLightCastsShadow);
    emscripten::function("viroSetLightInfluenceBitMask", &viroSetLightInfluenceBitMask);
    emscripten::function("viroSetLightShadowOpacity", &viroSetLightShadowOpacity);
    emscripten::function("viroSetLightShadowMapSize", &viroSetLightShadowMapSize);
    emscripten::function("viroSetLightShadowBias", &viroSetLightShadowBias);
    emscripten::function("viroSetLightShadowNearZ", &viroSetLightShadowNearZ);
    emscripten::function("viroSetLightShadowFarZ", &viroSetLightShadowFarZ);
    emscripten::function("viroSetLightShadowOrthographicSize", &viroSetLightShadowOrthographicSize);
    emscripten::function("viroAddLightToNode", &viroAddLightToNode);
    emscripten::function("viroRemoveLightFromNode", &viroRemoveLightFromNode);
    emscripten::function("viroDestroyLight", &viroDestroyLight);

    emscripten::function("viroSetNodeCamera", &viroSetNodeCamera);
    emscripten::function("viroSetActiveCameraNode", &viroSetActiveCameraNode);
    emscripten::function("viroSetCameraProjection", &viroSetCameraProjection);
    emscripten::function("viroSetCameraOrthographicScale", &viroSetCameraOrthographicScale);
    emscripten::function("viroSetCameraFieldOfView", &viroSetCameraFieldOfView);

    emscripten::function("viroSetModelLoadCallback", &viroSetModelLoadCallback);
    emscripten::function("viroLoadModel", &viroLoadModel);

    emscripten::function("viroSetAnimationCallback", &viroSetAnimationCallback);
    emscripten::function("viroGetAnimationKeys", &viroGetAnimationKeys);
    emscripten::function("viroStartAnimation", &viroStartAnimation);
    emscripten::function("viroPauseAnimation", &viroPauseAnimation);
    emscripten::function("viroResumeAnimation", &viroResumeAnimation);
    emscripten::function("viroStopAnimation", &viroStopAnimation);
    emscripten::function("viroCanPauseDeclarativeAnimations", &viroCanPauseDeclarativeAnimations);

    emscripten::function("viroBeginAnimation", &viroBeginAnimation);
    emscripten::function("viroCommitAnimation", &viroCommitAnimation);

    emscripten::function("viroInitAR", &viroInitAR);
    emscripten::function("viroSetFloorVisible", &viroSetFloorVisible);
    emscripten::function("viroARSetPose", &viroARSetPose);
    emscripten::function("viroARSetCameraBackground", &viroARSetCameraBackground);
    emscripten::function("viroARSetPointCloud", &viroARSetPointCloud);
    emscripten::function("viroARDisplayPointCloud", &viroARDisplayPointCloud);
    emscripten::function("viroARSetCameraImageSize", &viroARSetCameraImageSize);
    emscripten::function("viroARSetCameraIntrinsics", &viroARSetCameraIntrinsics);
}

// The module has no work to do at startup — JS calls initViroScene() once the
// canvas exists. An empty main() keeps the default emscripten entry happy so we
// don't need --no-entry.
int main() {
    return 0;
}

