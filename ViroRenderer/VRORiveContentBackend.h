//
//  VRORiveContentBackend.h
//  ViroRenderer
//
//  What VRORiveContent needs from a platform: a Rive scene to advance and a
//  texture to draw it into. Internal to VRORiveContent. Everything here is
//  called on the render thread, with VRORiveContent's lock held, except the
//  destructor and create().
//

#ifndef VRORiveContentBackend_h
#define VRORiveContentBackend_h

#include "VRORiveContent.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

enum class VRORivePointerEvent { Down, Move, Up };

/*
 A loaded file with its artboard, state machine and view model. Failures return
 false and set *error, keeping the previous content.
 */
class VRORiveScene {
public:
    virtual ~VRORiveScene() {}

    // Texture size: what the artboard is fitted into and pointers are in.
    virtual void setSize(int widthPx, int heightPx) = 0;

    // The two that name a state machine may set *error and still return true:
    // the artboard lacks it and its default is used.
    virtual bool load(const uint8_t *bytes, size_t length, const std::string &artboard,
                      const std::string &stateMachine, std::string *error) = 0;
    virtual bool selectArtboard(const std::string &artboard, const std::string &stateMachine,
                                std::string *error) = 0;
    virtual bool selectStateMachine(const std::string &stateMachine, std::string *error) = 0;
    virtual bool hasArtboard() const = 0;

    virtual bool setNumber(const std::string &path, float value, std::string *error) = 0;
    virtual bool setBoolean(const std::string &path, bool value, std::string *error) = 0;
    virtual bool setString(const std::string &path, const std::string &value,
                           std::string *error) = 0;
    virtual bool fireTrigger(const std::string &path, std::string *error) = 0;

    // Texture pixels. Returns true when the event reached Rive.
    virtual bool pointer(VRORivePointerEvent event, float xPx, float yPx, int pointerId) = 0;

    // Returns true while the content is still moving.
    virtual bool advance(float elapsedSeconds) = 0;
};

class VRORiveContentBackend {
public:
    enum class FrameStatus { None, Completed, Failed };

    // Defined by the platform. Null with *error set when the driver is not one
    // it can draw for.
    static std::unique_ptr<VRORiveContentBackend> create(std::shared_ptr<VRODriver> driver,
                                                         int widthPx, int heightPx,
                                                         const VRORiveContentOptions &options,
                                                         std::string *error);

    // Waits for submitted Rive frames to leave the GPU.
    virtual ~VRORiveContentBackend() {}

    virtual VRORiveScene &getScene() = 0;
    virtual std::shared_ptr<VROTexture> getTexture() = 0;

    // Once per frame, before anything else. Reports how the most recently
    // finished Rive frame ended, once, and shows it if it was not shown yet.
    virtual FrameStatus beginFrame(std::string *error) = 0;

    // False while drawing would have to wait for the GPU.
    virtual bool canRender() = 0;

    // Submits one frame of the scene at the given size.
    virtual bool render(int widthPx, int heightPx, std::string *error) = 0;
};

#endif /* VRORiveContentBackend_h */
