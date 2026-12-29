//
//  VRODracoTestStubs.mm
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
// The platform under the glTF loader: dispatches run inline, resources are local files,
// images are one white pixel and nothing reaches a GPU.
#include "VRODracoTestStubs.h"
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "VRODriver.h"
#include "VROImage.h"
#include "VROModelIOUtil.h"
#include "VROPlatformUtil.h"
#include "VROVertexBuffer.h"

void VROPlatformDispatchAsyncBackground(std::function<void()> fcn) { fcn(); }
void VROPlatformDispatchAsyncRenderer(std::function<void()> fcn) { fcn(); }
void VROPlatformDispatchAsyncApplication(std::function<void()> fcn) { fcn(); }
void VROPlatformDeleteFile(std::string filename) {}
std::string VROPlatformFindValueInResourceMap(std::string key, std::map<std::string, std::string> resourceMap) {
    return resourceMap[key];
}

class VROTestImage : public VROImage {
public:
    int getWidth() const { return 1; }
    int getHeight() const { return 1; }
    unsigned char *getData(size_t *length) { *length = 4; return _pixel; }
    void lock() {}
    void unlock() {}
private:
    unsigned char _pixel[4] = { 255, 255, 255, 255 };
};

std::shared_ptr<VROImage> VROPlatformLoadImageWithBufferedData(const std::vector<unsigned char> &rawData,
                                                               VROTextureInternalFormat format) {
    return std::make_shared<VROTestImage>();
}

std::shared_ptr<VROTexture> getBlankTexture(VROTextureType type) { return nullptr; }

static bool exists(const std::string &path) {
    FILE *file = fopen(path.c_str(), "rb");
    if (file) {
        fclose(file);
    }
    return file != nullptr;
}

std::string VROModelIOUtil::retrieveResource(std::string resource, VROResourceType type, bool *isTemp, bool *success) {
    *isTemp = false;
    *success = exists(resource);
    return resource;
}

void VROModelIOUtil::retrieveResourceAsync(std::string resource, VROResourceType type,
                                           std::function<void(std::string, bool)> onSuccess,
                                           std::function<void()> onFailure) {
    if (exists(resource)) {
        onSuccess(resource, false);
    } else {
        onFailure();
    }
}

void VROModelIOUtil::hydrateAsync(std::shared_ptr<VRONode> node, std::function<void()> finishedCallback,
                                  std::shared_ptr<VRODriver> &driver) {
    finishedCallback();
}

class VROTestVertexBuffer : public VROVertexBuffer {
public:
    VROTestVertexBuffer(std::shared_ptr<VROData> data) : VROVertexBuffer(data) {}
    void hydrate() {}
};

class VROTestDriver : public VRODriver {
public:
    void willRenderFrame(const VRORenderContext &context) {}
    void didRenderFrame(const VROFrameTimer &timer, const VRORenderContext &context) {}
    void willRenderEye(const VRORenderContext &context) {}
    void didRenderEye(const VRORenderContext &context) {}
    void pause() {}
    void resume() {}
    void readGPUType() {}
    VROGPUType getGPUType() { return VROGPUType::Normal; }
    void readDisplayFramebuffer() {}
    void setActiveTextureUnit(int unit) {}
    void bindTexture(int target, int texture) {}
    void bindTexture(int unit, int target, int texture) {}
    void setDepthWritingEnabled(bool enabled) {}
    void setDepthReadingEnabled(bool enabled) {}
    void setStencilTestEnabled(bool enabled) {}
    void setCullMode(VROCullMode cullMode) {}
    void setRenderTargetColorWritingMask(VROColorMask mask) {}
    void setMaterialColorWritingMask(VROColorMask mask) {}
    void bindShader(std::shared_ptr<VROShaderProgram> program) {}
    void unbindShader() {}
    bool bindRenderTarget(std::shared_ptr<VRORenderTarget> target, VRORenderTargetUnbindOp unbindOp) { return false; }
    void unbindRenderTarget() {}
    std::shared_ptr<VRORenderTarget> getRenderTarget() { return nullptr; }
    VROColorRenderingMode getColorRenderingMode() { return VROColorRenderingMode::NonLinear; }
    void setHasSoftwareGammaPass(bool softwareGamma) {}
    bool hasSoftwareGammaPass() const { return false; }
    bool isBloomSupported() { return false; }
    VROGeometrySubstrate *newGeometrySubstrate(const VROGeometry &geometry) { return nullptr; }
    VROMaterialSubstrate *newMaterialSubstrate(VROMaterial &material) { return nullptr; }
    VROTextureSubstrate *newTextureSubstrate(VROTextureType type, VROTextureFormat format,
                                             VROTextureInternalFormat internalFormat, bool sRGB,
                                             VROMipmapMode mipmapMode, std::vector<std::shared_ptr<VROData>> &data,
                                             int width, int height, std::vector<uint32_t> mipSizes,
                                             VROWrapMode wrapS, VROWrapMode wrapT, VROFilterMode minFilter,
                                             VROFilterMode magFilter, VROFilterMode mipFilter) { return nullptr; }
    std::shared_ptr<VRORenderTarget> newRenderTarget(VRORenderTargetType type, int numAttachments, int numImages,
                                                     bool enableMipmaps, bool needsDepthStencil) { return nullptr; }
    std::shared_ptr<VROVertexBuffer> newVertexBuffer(std::shared_ptr<VROData> data) {
        return std::make_shared<VROTestVertexBuffer>(data);
    }
    std::shared_ptr<VRORenderTarget> getDisplay() { return nullptr; }
    std::shared_ptr<VROImagePostProcess> newImagePostProcess(std::shared_ptr<VROShaderProgram> shader) { return nullptr; }
    std::shared_ptr<VROVideoTextureCache> newVideoTextureCache() { return nullptr; }
    std::shared_ptr<VROSound> newSound(std::shared_ptr<VROSoundData> data, VROSoundType type) { return nullptr; }
    std::shared_ptr<VROSound> newSound(std::string resource, VROResourceType resourceType, VROSoundType type) { return nullptr; }
    std::shared_ptr<VROAudioPlayer> newAudioPlayer(std::shared_ptr<VROSoundData> data) { return nullptr; }
    std::shared_ptr<VROAudioPlayer> newAudioPlayer(std::string path, bool isLocal) { return nullptr; }
    std::shared_ptr<VROTypefaceCollection> newTypefaceCollection(std::string typefaces, int size, VROFontStyle style,
                                                                 VROFontWeight weight) { return nullptr; }
    void setSoundRoom(float sizeX, float sizeY, float sizeZ, std::string wallMaterial,
                      std::string ceilingMaterial, std::string floorMaterial) {}
    void setBlendingMode(VROBlendMode mode) {}
    std::shared_ptr<VROFrameScheduler> getFrameScheduler() { return nullptr; }
    void *getGraphicsContext() { return nullptr; }
};

std::shared_ptr<VRODriver> VROTestCreateDriver() {
    return std::make_shared<VROTestDriver>();
}
