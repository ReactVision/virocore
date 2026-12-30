//
//  VRORiveMetalScene.h
//  ViroKit
//
//  A Rive file drawn with Rive's Metal renderer (rive::gpu::RenderContextMetalImpl)
//  into textures the caller owns. The only class whose implementation includes
//  rive's Metal headers.
//
//  Metal objects cross this interface as unowned void * (id bridged without a
//  transfer): the implementation is built with ARC, as the Rive archives are,
//  and its callers in the visionOS and macOS targets are not.
//
//  Used from one thread at a time.
//

#ifndef VRORiveMetalScene_h
#define VRORiveMetalScene_h

#include "VRORiveContentBackend.h"

class VRORiveMetalScene final : public VRORiveScene {
public:
    enum class FrameState { Pending, Completed, Failed };

    // device: id<MTLDevice>. Creates Rive's render context and its pipelines.
    static std::unique_ptr<VRORiveMetalScene> create(void *device,
                                                     const VRORiveContentOptions &options,
                                                     std::string *error);
    // Waits for frames in flight, which Rive's completion handlers refer to.
    ~VRORiveMetalScene() override;
    VRORiveMetalScene(const VRORiveMetalScene &) = delete;
    VRORiveMetalScene &operator=(const VRORiveMetalScene &) = delete;

    // VRORiveScene
    void setSize(int widthPx, int heightPx) override;
    bool load(const uint8_t *bytes, size_t length, const std::string &artboard,
              const std::string &stateMachine, std::string *error) override;
    bool selectArtboard(const std::string &artboard, const std::string &stateMachine,
                        std::string *error) override;
    bool selectStateMachine(const std::string &stateMachine, std::string *error) override;
    bool hasArtboard() const override;
    bool setNumber(const std::string &path, float value, std::string *error) override;
    bool setBoolean(const std::string &path, bool value, std::string *error) override;
    bool setString(const std::string &path, const std::string &value, std::string *error) override;
    bool fireTrigger(const std::string &path, std::string *error) override;
    bool pointer(VRORivePointerEvent event, float xPx, float yPx, int pointerId) override;
    bool advance(float elapsedSeconds) override;

    // False while as many frames are on the GPU as Rive has buffers for;
    // rendering then would block until one finishes.
    bool canRender() const;

    /*
     Draws one frame into texture and commits it in a command buffer of its own.
     Anything committed to the same queue afterwards sees the finished frame.

     commandQueue: id<MTLCommandQueue>.
     texture: id<MTLTexture>, RGBA8Unorm or BGRA8Unorm, render target usage.

     Returns the frame's number, or 0 with *error set.
     */
    uint64_t render(void *commandQueue, void *texture, std::string *error);

    // How a frame returned by render() is doing. *error is set for Failed.
    FrameState getFrameState(uint64_t frame, std::string *error) const;

    // How the latest of the frames that finished since the last call ended, for
    // VRORiveContentBackend::beginFrame().
    VRORiveContentBackend::FrameStatus pollFrames(std::string *error);

    // Blocks until no frame is on the GPU.
    void waitUntilIdle();

private:
    struct State;
    explicit VRORiveMetalScene(std::unique_ptr<State> state);
    std::unique_ptr<State> _state;
};

#endif /* VRORiveMetalScene_h */
