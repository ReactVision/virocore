//
//  VRORiveContent.h
//  ViroRenderer
//
//  A Rive artboard as scene content on Apple platforms: visionOS and macOS
//  (Metal driver) and iOS (OpenGL ES driver). The content owns a texture that
//  Rive's Metal renderer draws into. Put that texture on any geometry with
//  applyTo(); depth, transforms and hit testing are then the geometry's own.
//
//  Android uses VRORivePanel instead (docs/RIVE_RUNTIME.md). Build, linking and
//  the open checks are in docs/RIVE_APPLE.md. Without the Rive archives
//  (VIRO_WITH_RIVE unset or 0) this still compiles: isAvailable() is false and
//  create() logs and returns null.
//
//  Use:
//      auto content = VRORiveContent::create(driver, 512, 512);
//      content->loadFile(bytes, length);
//      renderer->getFrameSynchronizer()->addFrameListener(content);
//      auto surface = VROSurface::createSurface(1, 1);
//      content->applyTo(surface->getMaterials().front());
//
//  The frame synchronizer holds its listeners weakly, so the host keeps the
//  shared_ptr for as long as the content should animate.
//
//  Threading: every method may be called from any thread except where noted.
//  Calls that change the content are queued and applied, in order, at the next
//  frame, on the render thread, before one advance and at most one Rive frame.
//  A frame is drawn only while the state machine is moving or after a queued
//  call changed something; settled content costs nothing but the listener call.
//
//  Colour: premultiplied alpha, sRGB-encoded bytes, transparent where the
//  artboard draws nothing. The texture decodes to linear when sampled if the
//  driver shades in linear space.
//

#ifndef VRORiveContent_h
#define VRORiveContent_h

#include "VROFrameListener.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

class VRODriver;
class VROHitTestResult;
class VROMaterial;
class VROMatrix4f;
class VROSurface;
class VROTexture;
class VROVector3f;

// How the artboard is fitted into the texture. Mirrors rive::Fit without
// Fit::layout, with the same values as VRORivePanelFit.
enum class VRORiveFit : int32_t {
    Fill = 0,
    Contain = 1,
    Cover = 2,
    FitWidth = 3,
    FitHeight = 4,
    None = 5,
    ScaleDown = 6,
};

struct VRORiveContentOptions {
    VRORiveFit fit = VRORiveFit::Contain;
    // rive::Alignment: -1 left/top, 0 centre, 1 right/bottom.
    float alignmentX = 0.0f;
    float alignmentY = 0.0f;
    // Straight (unpremultiplied) 0xAARRGGBB drawn behind the artboard. Alpha 0
    // draws nothing.
    uint32_t backgroundColor = 0x00000000u;
    // Clips the content to a rounded rect, in texture pixels. A press that
    // starts in a clipped corner does not reach Rive.
    float cornerRadiusPx = 0.0f;
};

class VRORiveContent : public VROFrameListener {

public:

    // True when this build links the Rive archives.
    static bool isAvailable();

    // Returns null, with a log line, when Rive is not in this build, the size
    // is outside 1..8192, or the driver has no backend. Compiles GPU pipelines,
    // so call it ahead of time rather than in the middle of an animation.
    static std::shared_ptr<VRORiveContent> create(std::shared_ptr<VRODriver> driver,
                                                  int widthPx, int heightPx,
                                                  VRORiveContentOptions options = VRORiveContentOptions());

    virtual ~VRORiveContent();
    VRORiveContent(const VRORiveContent &) = delete;
    VRORiveContent &operator=(const VRORiveContent &) = delete;

    /*
     Queued calls. Each returns false when it is rejected before queueing: the
     content is disposed, an argument is out of range, or 4096 calls are waiting
     because no frames are being rendered. A call that fails when it is applied
     (a file that does not import, an unknown name) is logged, is reported by
     getLastError() and leaves the content as it was.
     */

    // Copies the bytes (up to 64 MiB). Replaces the current file. Instantiates
    // the artboard and state machine named by the latest select calls, or the
    // file's defaults.
    bool loadFile(const uint8_t *bytes, size_t length);
    // An empty name selects the default.
    bool selectArtboard(const std::string &name);
    bool selectStateMachine(const std::string &name);

    // View-model writes by property path on the artboard's default view-model
    // instance.
    bool setNumber(const std::string &path, float value);
    bool setBoolean(const std::string &path, bool value);
    bool setString(const std::string &path, const std::string &value);
    bool fireTrigger(const std::string &path);

    // Texture pixels, origin top-left. getPointerPosition() gives them for a
    // hit on a VROSurface.
    bool pointerDown(float xPx, float yPx, int pointerId = 0);
    bool pointerMove(float xPx, float yPx, int pointerId = 0);
    bool pointerUp(float xPx, float yPx, int pointerId = 0);

    // Paused content keeps its last frame and still applies queued calls. It
    // redraws once when resumed.
    bool setPaused(bool paused);
    // The old frame stays on the geometry until the new size has been drawn.
    bool resize(int widthPx, int heightPx);

    /*
     The texture Rive draws into: the same object for the content's lifetime,
     across resize() and dispose(). It holds nothing defined before the first
     frame.
     */
    std::shared_ptr<VROTexture> getTexture() const;

    /*
     Sets the material up to show the texture unchanged: diffuse texture on
     white, Constant lighting, PremultiplyAlpha blending, no tone mapping. Call
     it where the material may be changed (VROMaterial is thread restricted).
     The node's opacity scales alpha but not the premultiplied colour, so fade
     content inside the artboard rather than with node opacity.
     */
    void applyTo(const std::shared_ptr<VROMaterial> &material) const;

    /*
     Converts a world-space hit location on a surface showing this content to
     pointer coordinates. Follows the surface's u/v range but not a texture
     coordinate transform. Locations beyond the surface's edge give coordinates
     beyond the texture's, so a drag can be followed off the edge. False when
     the surface or the transform is degenerate.
     */
    bool getPointerPosition(const VROVector3f &worldLocation, const VROMatrix4f &surfaceTransform,
                            const VROSurface &surface, float *outXPx, float *outYPx) const;
    // Same, for a hit test result whose node's geometry is a VROSurface.
    bool getPointerPosition(const VROHitTestResult &hit, float *outXPx, float *outYPx) const;

    int getWidth() const;
    int getHeight() const;
    // False until a file has loaded.
    bool hasArtboard() const;
    // True while a call is queued or another Rive frame is wanted. False for
    // settled, paused and disposed content.
    bool needsFrame() const;
    // Rive frames submitted to the GPU so far.
    uint64_t getFrameCount() const;
    // The latest failure, empty if there was none.
    std::string getLastError() const;

    /*
     Applies queued calls, advances by elapsedSeconds (at most 0.1) and draws if
     needed. onFrameWillRender() calls it with the time since the last frame.
     Call it directly only when rendering without a VRORenderer. Render thread
     only.
     */
    void update(float elapsedSeconds);

    /*
     Releases every Rive and Metal object, after waiting for Rive frames the GPU
     has not finished. The texture keeps the last frame while something still
     uses it. Idempotent; every later call is rejected. The destructor does the
     same.
     */
    void dispose();

    // VROFrameListener
    void onFrameWillRender(const VRORenderContext &context) override;
    void onFrameDidRender(const VRORenderContext &context) override;

private:

    struct Impl;
    explicit VRORiveContent(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> _impl;

};

#endif /* VRORiveContent_h */
