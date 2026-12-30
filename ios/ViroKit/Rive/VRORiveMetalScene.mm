//
//  VRORiveMetalScene.mm
//  ViroKit
//
//  Compiled with the flags the Rive archives use (docs/RIVE_APPLE.md), ARC
//  included.
//
//  Rules of rive::gpu::RenderContextMetalImpl this file relies on
//  (renderer/src/metal/render_context_metal_impl.mm):
//    - prepareToFlush() locks one of kBufferRingSize buffer sets and postFlush()
//      adds a completion handler to the command buffer that unlocks it. A flush
//      without a command buffer would therefore never unlock, and one whose
//      command buffer is never committed would block a later flush. Each frame
//      here has its own command buffer, committed right after the flush.
//    - The handler refers to the render context, so the context has to outlive
//      every command buffer.
//    - Pipelines exist for RGBA8Unorm and BGRA8Unorm attachments only. An sRGB
//      view is for sampling, never for drawing.
//    - Only rasterOrdering and atomics are implemented.
//

#if VIRO_WITH_RIVE

#include "VRORiveRuntimeConfig.h"

#include "VRORiveMetalScene.h"

#include "../../../android/sharedCode/src/main/cpp/VRORivePanelPlayer.h"

#include "rive/renderer/metal/render_context_metal_impl.h"
#include "rive/renderer/render_context.hpp"
#include "rive/renderer/rive_renderer.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

namespace {

// One more than Rive can have in flight, so a pending frame is never evicted.
const int kTrackedFrames = rive::gpu::kBufferRingSize + 1;

struct SubmittedFrame {
    uint64_t number = 0;
    id<MTLCommandBuffer> commandBuffer = nil;
};

bool isPending(const SubmittedFrame &frame) {
    if (frame.commandBuffer == nil) return false;
    const MTLCommandBufferStatus status = frame.commandBuffer.status;
    return status != MTLCommandBufferStatusCompleted && status != MTLCommandBufferStatusError;
}

// VRORiveFit is passed on as VRORivePanelFit.
static_assert(int(VRORiveFit::Fill) == int(VRORivePanelFit::Fill) &&
              int(VRORiveFit::Contain) == int(VRORivePanelFit::Contain) &&
              int(VRORiveFit::Cover) == int(VRORivePanelFit::Cover) &&
              int(VRORiveFit::FitWidth) == int(VRORivePanelFit::FitWidth) &&
              int(VRORiveFit::FitHeight) == int(VRORivePanelFit::FitHeight) &&
              int(VRORiveFit::None) == int(VRORivePanelFit::None) &&
              int(VRORiveFit::ScaleDown) == int(VRORivePanelFit::ScaleDown),
              "VRORiveFit and VRORivePanelFit have the same values");

} // namespace

struct VRORiveMetalScene::State {
    // Declared first, destroyed last: every rive object below may hold GPU
    // resources from this context.
    std::unique_ptr<rive::gpu::RenderContext> context;
    rive::rcp<rive::gpu::RenderTargetMetal> target;
    VRORivePanelPlayer player;
    VRORivePointerRouter router;

    VRORiveContentOptions options;
    int width = 0;
    int height = 0;

    id<MTLCommandQueue> queue = nil;
    SubmittedFrame frames[kTrackedFrames];
    uint64_t frameNumber = 0;
    // Every frame up to this one has been reported by pollFrames().
    uint64_t reportedFrame = 0;
    // Entered per frame, left by its last completion handler.
    dispatch_group_t handlers = dispatch_group_create();

    rive::gpu::RenderContextMetalImpl *metal() {
        return context->static_impl_cast<rive::gpu::RenderContextMetalImpl>();
    }

    VRORiveAffine artboardToTexture() const {
        return VRORiveComputeAlignment(static_cast<VRORivePanelFit>(options.fit),
                                       options.alignmentX, options.alignmentY,
                                       float(width), float(height), player.artboardBounds());
    }

    // The newest frame such that it and every earlier one are off the GPU.
    uint64_t safeFrameNumber() const {
        uint64_t safe = frameNumber;
        for (const SubmittedFrame &frame : frames) {
            if (isPending(frame) && frame.number - 1 < safe) safe = frame.number - 1;
        }
        return safe;
    }
};

std::unique_ptr<VRORiveMetalScene> VRORiveMetalScene::create(void *device,
                                                             const VRORiveContentOptions &options,
                                                             std::string *error) {
    id<MTLDevice> gpu = (__bridge id<MTLDevice>)device;
    if (gpu == nil) {
        *error = "no Metal device";
        return nullptr;
    }
    std::unique_ptr<State> state(new State());
    @autoreleasepool {
        // Never null. If the metallib in the archive does not load on this
        // device Rive logs it and draws nothing.
        state->context = rive::gpu::RenderContextMetalImpl::MakeContext(gpu);
    }
    const rive::gpu::InterlockMode mode =
        state->context->selectInterlockMode(rive::gpu::RenderContext::FrameDescriptor());
    if (mode != rive::gpu::InterlockMode::rasterOrdering &&
        mode != rive::gpu::InterlockMode::atomics) {
        *error = "this GPU supports neither of the modes Rive's Metal renderer draws in";
        return nullptr;
    }
    NSLog(@"VRORiveContent: Rive draws with %s on %@",
          mode == rive::gpu::InterlockMode::rasterOrdering ? "rasterOrdering" : "atomics",
          gpu.name);
    state->options = options;
    return std::unique_ptr<VRORiveMetalScene>(new VRORiveMetalScene(std::move(state)));
}

VRORiveMetalScene::VRORiveMetalScene(std::unique_ptr<State> state) : _state(std::move(state)) {}

VRORiveMetalScene::~VRORiveMetalScene() { waitUntilIdle(); }

void VRORiveMetalScene::setSize(int widthPx, int heightPx) {
    _state->width = widthPx;
    _state->height = heightPx;
}

bool VRORiveMetalScene::load(const uint8_t *bytes, size_t length, const std::string &artboard,
                             const std::string &stateMachine, std::string *error) {
    if (!_state->player.load(_state->context.get(), bytes, length, artboard, stateMachine, error)) {
        return false;
    }
    _state->router.reset();
    return true;
}

bool VRORiveMetalScene::selectArtboard(const std::string &artboard, const std::string &stateMachine,
                                       std::string *error) {
    if (!_state->player.selectArtboard(artboard, stateMachine, error)) return false;
    _state->router.reset();
    return true;
}

bool VRORiveMetalScene::selectStateMachine(const std::string &stateMachine, std::string *error) {
    if (!_state->player.selectStateMachine(stateMachine, error)) return false;
    _state->router.reset();
    return true;
}

bool VRORiveMetalScene::hasArtboard() const { return _state->player.hasArtboard(); }

bool VRORiveMetalScene::setNumber(const std::string &path, float value, std::string *error) {
    return _state->player.setNumber(path, value, error);
}

bool VRORiveMetalScene::setBoolean(const std::string &path, bool value, std::string *error) {
    return _state->player.setBoolean(path, value, error);
}

bool VRORiveMetalScene::setString(const std::string &path, const std::string &value,
                                  std::string *error) {
    return _state->player.setString(path, value, error);
}

bool VRORiveMetalScene::fireTrigger(const std::string &path, std::string *error) {
    return _state->player.fireTrigger(path, error);
}

bool VRORiveMetalScene::pointer(VRORivePointerEvent event, float xPx, float yPx, int pointerId) {
    State &s = *_state;
    const VRORivePointerPhase phase = event == VRORivePointerEvent::Down ? VRORivePointerPhase::Down
                                      : event == VRORivePointerEvent::Move
                                          ? VRORivePointerPhase::Move
                                          : VRORivePointerPhase::Up;
    // Routed even with no artboard to send it to, so an up still releases a
    // captured pointer and its next press starts fresh.
    const bool inside = VRORiveRoundedRectContains(xPx, yPx, float(s.width), float(s.height),
                                                   s.options.cornerRadiusPx);
    const VRORivePointerAction action = s.router.route(phase, inside, pointerId);
    if (action == VRORivePointerAction::Drop || !s.player.hasArtboard()) return false;
    // The inverse of the transform the frame is drawn with, so what is hit is
    // what is drawn.
    VRORiveAffine textureToArtboard;
    if (!VRORiveInvert(s.artboardToTexture(), &textureToArtboard)) return false;
    float artboardX = 0.0f, artboardY = 0.0f;
    VRORiveMapPoint(textureToArtboard, xPx, yPx, &artboardX, &artboardY);
    s.player.pointer(action, artboardX, artboardY, pointerId);
    return true;
}

bool VRORiveMetalScene::advance(float elapsedSeconds) {
    return _state->player.advance(elapsedSeconds);
}

bool VRORiveMetalScene::canRender() const {
    int pending = 0;
    for (const SubmittedFrame &frame : _state->frames) {
        if (isPending(frame)) ++pending;
    }
    return pending < rive::gpu::kBufferRingSize;
}

uint64_t VRORiveMetalScene::render(void *commandQueue, void *texture, std::string *error) {
    State &s = *_state;
    @autoreleasepool {
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)commandQueue;
        id<MTLTexture> destination = (__bridge id<MTLTexture>)texture;
        if (destination == nil) {
            *error = "no texture to draw into";
            return 0;
        }
        if (s.queue != queue) {
            // Commit order says nothing across queues.
            waitUntilIdle();
            s.queue = queue;
        }
        id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
        if (commandBuffer == nil) {
            *error = "no command buffer";
            return 0;
        }
        commandBuffer.label = @"VRORiveContent";

        if (s.target == nullptr || !s.target->compatibleWith(destination)) {
            s.target = s.metal()->makeRenderTarget(destination.pixelFormat,
                                                   uint32_t(destination.width),
                                                   uint32_t(destination.height));
        }
        s.target->setTargetTexture(destination);

        rive::gpu::RenderContext::FrameDescriptor frame;
        frame.renderTargetWidth = s.target->width();
        frame.renderTargetHeight = s.target->height();
        frame.loadAction = rive::gpu::LoadAction::clear;
        frame.clearColor = 0x00000000u;
        s.context->beginFrame(frame);
        {
            rive::RiveRenderer renderer(s.context.get());
            s.player.draw(s.context.get(), &renderer, s.width, s.height, s.artboardToTexture(),
                          s.options.cornerRadiusPx, s.options.backgroundColor);
        }
        rive::gpu::RenderContext::FlushResources flush;
        flush.renderTarget = s.target.get();
        flush.externalCommandBuffer = (__bridge void *)commandBuffer;
        flush.safeFrameNumber = s.safeFrameNumber();
        flush.currentFrameNumber = ++s.frameNumber;
        s.context->flush(flush);
        // The command buffer keeps the texture for as long as it needs it.
        s.target->setTargetTexture(nil);

        // Added after Rive's own handler, for waitUntilIdle().
        dispatch_group_t handlers = s.handlers;
        dispatch_group_enter(handlers);
        [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer>) {
          dispatch_group_leave(handlers);
        }];
        [commandBuffer commit];

        SubmittedFrame &slot = s.frames[s.frameNumber % kTrackedFrames];
        slot.number = s.frameNumber;
        slot.commandBuffer = commandBuffer;
    }
    return s.frameNumber;
}

VRORiveMetalScene::FrameState VRORiveMetalScene::getFrameState(uint64_t frame,
                                                               std::string *error) const {
    const SubmittedFrame &slot = _state->frames[frame % kTrackedFrames];
    if (slot.number != frame || slot.commandBuffer == nil) {
        // Replaced by a later frame, which cannot happen while it is pending.
        return FrameState::Completed;
    }
    if (isPending(slot)) return FrameState::Pending;
    if (slot.commandBuffer.status == MTLCommandBufferStatusError) {
        NSError *failure = slot.commandBuffer.error;
        *error = failure != nil ? failure.localizedDescription.UTF8String : "command buffer failed";
        return FrameState::Failed;
    }
    return FrameState::Completed;
}

VRORiveContentBackend::FrameStatus VRORiveMetalScene::pollFrames(std::string *error) {
    VRORiveContentBackend::FrameStatus status = VRORiveContentBackend::FrameStatus::None;
    while (_state->reportedFrame < _state->frameNumber) {
        const FrameState state = getFrameState(_state->reportedFrame + 1, error);
        if (state == FrameState::Pending) break;
        ++_state->reportedFrame;
        status = state == FrameState::Failed ? VRORiveContentBackend::FrameStatus::Failed
                                             : VRORiveContentBackend::FrameStatus::Completed;
    }
    return status;
}

void VRORiveMetalScene::waitUntilIdle() {
    for (const SubmittedFrame &frame : _state->frames) {
        if (isPending(frame)) [frame.commandBuffer waitUntilCompleted];
    }
    // The buffers are finished; now their handlers, which unlock Rive's ring.
    dispatch_group_wait(_state->handlers, DISPATCH_TIME_FOREVER);
}

#endif // VIRO_WITH_RIVE
