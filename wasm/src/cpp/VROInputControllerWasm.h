//
//  VROInputControllerWasm.h
//  ViroRenderer
//
//  Copyright © 2018 Viro Media. All rights reserved.
//

#ifndef VROInputControllerWasm_H
#define VROInputControllerWasm_H

#include <memory>
#include "VRORenderContext.h"
#include "VROInputControllerBase.h"
#include "VROInputPresenterWasm.h"
#include "VROCamera.h"
#include "VROMatrix4f.h"

class VROInputControllerWasm : public VROInputControllerBase {

public:
    // A mouse or finger lands exactly where it is put, so no click grace (see VROInputControllerBase).
    VROInputControllerWasm(std::shared_ptr<VRODriver> driver) : VROInputControllerBase(driver) {
        _clickGraceEnabled = false;
    }
    virtual ~VROInputControllerWasm() {}
    virtual VROVector3f getDragForwardOffset();
    virtual void onProcess(const VROCamera &camera);

    virtual std::string getHeadset() {
        return "cardboard";
    }
    virtual std::string getController() {
        return "cardboard";
    }

    // Feed a DOM pointer/touch event. action: 0 = down, 1 = move, 2 = up.
    // x/y are in device pixels with a top-left origin (as DOM events report,
    // scaled to the canvas backing store); the y-flip to GL's bottom-left
    // origin is handled internally.
    void onScreenTouch(int action, float x, float y);

    // Two-finger gestures, as VROInputControllerAR takes them from the platform:
    // state is 1 start, 2 move, 3 end; x/y the fingers' midpoint, which picks the
    // node at the start. scale is cumulative from 1, radians counterclockwise.
    void onPinch(int state, float scale, float x, float y);
    void onRotate(int state, float radians, float x, float y);

    // A mouse over the canvas with no button held: hover follows it, as a
    // headset's controller ray does, instead of the screen-centre gaze. Touch
    // and AR never call this, so they keep the gaze. x/y as onScreenTouch.
    void setPointerHover(float x, float y);
    void clearPointerHover();

    // Called once per frame by the view with the same view/projection/viewport
    // used for rendering, so touch rays can be unprojected consistently.
    void setRenderState(VROMatrix4f view, VROMatrix4f projection,
                        int viewportWidth, int viewportHeight);

    // Legacy no-arg-position entry: treats the touch as hitting the screen
    // center. Retained for compatibility with the original stub.
    void updateScreenTouch(int touchAction);

protected:

    std::shared_ptr<VROInputPresenter> createPresenter(std::shared_ptr<VRODriver> driver) {
        return std::make_shared<VROInputPresenterWasm>();
    }

private:

    void updateOrientation(const VROCamera &camera);
    VROVector3f calculateCameraRay(float x, float y);

    VROCamera _latestCamera;
    VROMatrix4f _view;
    VROMatrix4f _projection;
    int _viewportWidth = 0;
    int _viewportHeight = 0;
    // Last pointer position in canvas device pixels, written by hover
    // (setPointerHover) and by a held pointer (onScreenTouch).
    float _pointerX = 0;
    float _pointerY = 0;
    bool _pointerHover = false;

    // Pointer held between DOM down and up. While it is held the per-frame
    // update aims along the pointer instead of the camera forward, so the frame
    // loop does not pull a dragged node to screen center.
    bool _pointerDown = false;

};
#endif
