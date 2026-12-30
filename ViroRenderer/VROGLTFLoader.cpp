//
//  VROGLTFLoader.cpp
//  ViroRenderer
//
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

#define TINYGLTF_IMPLEMENTATION 1
#define TINYGLTF_NO_STB_IMAGE_WRITE 1
#define TINYGLTF_NO_STB_IMAGE 1

#include "VROGLTFLoader.h"
#include "tiny_gltf.h"
#include "VROLog.h"
#include "VROPlatformUtil.h"
#include "VRONode.h"
#include "VROByteBuffer.h"
#include "VROGeometry.h"
#include "VROMaterial.h"
#include "VROBox.h"
#include "VROGeometryUtil.h"
#include "VROSurface.h"
#include "VROTestUtil.h"
#include "VROCompress.h"
#include "VROModelIOUtil.h"
#include "extension/VROEngineMetrics.h"
#include "extension/VROEngineAccessorBackend.h"
#include "VROBone.h"
#include "VROKeyframeAnimation.h"
#include "VROTimingFunction.h"
#include "VROSkeletalAnimation.h"
#include "VROSkeleton.h"
#include "VROBoneUBO.h"
#if VRO_METAL
#include "VROBoneUBOMetal.h"
#endif
#include "VROLog.h"
#include "VROShaderFactory.h"
#include "VROShaderModifier.h"
#include "VROShaderProgram.h"
#include "VROMorpher.h"
#include "VRONodeCamera.h"
#include "VROLight.h"
#include "VROKTX2Texture.h"
#include "VROTransaction.h"
#include "VROAnimationFloat.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <functional>
#include <limits>
#include <set>

static std::string kVROGLTFInputSamplerKey = "timeInput";
// Held while one model is built through the static caches below; see loadGLTFFromResource.
static std::mutex sLoadMutex;
std::map<std::string, std::shared_ptr<VROVertexBuffer>> VROGLTFLoader::_dataCache;
std::map<std::string, std::shared_ptr<VROTexture>> VROGLTFLoader::_textureCache;
std::map<int, std::shared_ptr<VROSkeleton>> VROGLTFLoader::_skinIndexToSkeleton;
std::map<int, std::map<int, std::vector<std::shared_ptr<VROKeyframeAnimation>>>> VROGLTFLoader::_nodeKeyFrameAnims;
std::map<int, std::vector<std::shared_ptr<VROSkeletalAnimation>>> VROGLTFLoader::_skinSkeletalAnims;
std::map<int, std::shared_ptr<VROSkinner>> VROGLTFLoader::_skinMap;

// An map of all skinner joint index to its corresponding node index (provided by tinygLTF).
std::map<int, std::map<int,int>> VROGLTFLoader::_skinIndexToJointNodeIndex;

// An map of all skinner joint index to its skinner child joint indexes (Not Nodes).
// Note: the first joint index at 0 is not necessairly the root joint. This is only the
// order of which the inverse bind data is provided in the gLTF JSON structure.
std::map<int, std::map<int,std::vector<int>>> VROGLTFLoader::_skinIndexToJointChildJoints;

// An map of all root skeleton joint indexes.
std::map<int, int> VROGLTFLoader::_skinIndexToSkeletonRootJoint;

// Per-mesh bone attribute sources, populated during processMesh and consumed in processNode.
std::map<int, std::shared_ptr<VROGeometrySource>> VROGLTFLoader::_meshBoneIndices;
std::map<int, std::shared_ptr<VROGeometrySource>> VROGLTFLoader::_meshBoneWeights;

// Node parent map: nodeIndex → parentNodeIndex (built in processSkinner).
std::map<int, int> VROGLTFLoader::_nodeParentMap;
std::map<int, std::set<int>> VROGLTFLoader::_skinMeshAncestors;

// Bind-pose data for animated nodes — populated in processNode, used by injectBindPoseAnimations.
std::map<int, std::shared_ptr<VRONode>> VROGLTFLoader::_nodeGLTFMap;
std::map<int, VROVector3f>   VROGLTFLoader::_nodeBindPos;
std::map<int, VROVector3f>   VROGLTFLoader::_nodeBindScale;
std::map<int, VROQuaternion> VROGLTFLoader::_nodeBindRot;

#pragma mark - glTF extensions (KHR_texture_transform, KHR_node_visibility, KHR_animation_pointer)

namespace {

double gltfNumber(const tinygltf::Value &v, double fallback) {
    if (v.IsNumber()) {
        return v.Get<double>();
    }
    if (v.IsInt()) {
        return (double) v.Get<int>();
    }
    return fallback;
}

/*
 A texture info's KHR_texture_transform, plus the UV set it samples (texCoord, which
 the extension may override).
 */
struct GLTFTextureTransform {
    float offset[2] = { 0, 0 };
    float rotation = 0;
    float scale[2] = { 1, 1 };
    int texCoord = 0;
    bool present = false;
};

GLTFTextureTransform readTextureTransform(const tinygltf::Parameter &textureInfo) {
    GLTFTextureTransform t;
    auto tc = textureInfo.json_double_value.find("texCoord");
    if (tc != textureInfo.json_double_value.end()) {
        t.texCoord = (int) tc->second;
    }
    auto ext = textureInfo.extensions.find("KHR_texture_transform");
    if (ext == textureInfo.extensions.end() || !ext->second.IsObject()) {
        return t;
    }
    const tinygltf::Value &v = ext->second;
    t.present = true;
    if (v.Has("offset") && v.Get("offset").ArrayLen() >= 2) {
        t.offset[0] = (float) gltfNumber(v.Get("offset").Get(0), 0);
        t.offset[1] = (float) gltfNumber(v.Get("offset").Get(1), 0);
    }
    if (v.Has("scale") && v.Get("scale").ArrayLen() >= 2) {
        t.scale[0] = (float) gltfNumber(v.Get("scale").Get(0), 1);
        t.scale[1] = (float) gltfNumber(v.Get("scale").Get(1), 1);
    }
    if (v.Has("rotation")) {
        t.rotation = (float) gltfNumber(v.Get("rotation"), 0);
    }
    if (v.Has("texCoord")) {
        t.texCoord = (int) gltfNumber(v.Get("texCoord"), t.texCoord);
    }
    return t;
}

/*
 The KHR_texture_transform matrix, T * R * S, as a column-major 4x4 acting on (u, v, 0, 1):
   u' =  cos(r) * sx * u + sin(r) * sy * v + ox
   v' = -sin(r) * sx * u + cos(r) * sy * v + oy
 */
VROMatrix4f textureTransformMatrix(const GLTFTextureTransform &t) {
    float c = cosf(t.rotation);
    float s = sinf(t.rotation);
    float m[16] = { 0 };
    m[0]  =  c * t.scale[0];
    m[1]  = -s * t.scale[0];
    m[4]  =  s * t.scale[1];
    m[5]  =  c * t.scale[1];
    m[10] = 1;
    m[12] = t.offset[0];
    m[13] = t.offset[1];
    m[15] = 1;
    return VROMatrix4f(m);
}

/*
 The texture info whose transform and UV set the material uses. Viro samples every
 texture of a material with one set of texture coordinates, so the base color
 texture decides, else the first other texture the material has.
 */
const tinygltf::Parameter *primaryTextureInfo(const tinygltf::Material &gMat) {
    auto base = gMat.pbrValues.find("baseColorTexture");
    if (base != gMat.pbrValues.end() && base->second.TextureIndex() >= 0) {
        return &base->second;
    }
    for (const char *name : { "emissiveTexture", "normalTexture", "occlusionTexture" }) {
        auto it = gMat.additionalValues.find(name);
        if (it != gMat.additionalValues.end() && it->second.TextureIndex() >= 0) {
            return &it->second;
        }
    }
    auto mr = gMat.pbrValues.find("metallicRoughnessTexture");
    if (mr != gMat.pbrValues.end() && mr->second.TextureIndex() >= 0) {
        return &mr->second;
    }
    return nullptr;
}

/*
 The UV set a material's occlusion map samples, when it is not the set its other
 textures sample (a lightmap on TEXCOORD_1); -1 otherwise.
 */
int occlusionOwnTexcoordSet(const tinygltf::Model &gModel, int materialIndex, int primarySet) {
    if (materialIndex < 0 || materialIndex >= (int) gModel.materials.size()) {
        return -1;
    }
    const tinygltf::Material &gMat = gModel.materials[materialIndex];
    auto occlusion = gMat.additionalValues.find("occlusionTexture");
    if (occlusion == gMat.additionalValues.end() || occlusion->second.TextureIndex() < 0) {
        return -1;
    }
    int set = readTextureTransform(occlusion->second).texCoord;
    return set == primarySet ? -1 : set;
}

GLTFTextureTransform materialTextureTransform(const tinygltf::Model &gModel, int materialIndex) {
    if (materialIndex < 0 || materialIndex >= (int) gModel.materials.size()) {
        return GLTFTextureTransform();
    }
    const tinygltf::Parameter *info = primaryTextureInfo(gModel.materials[materialIndex]);
    return info ? readTextureTransform(*info) : GLTFTextureTransform();
}

/*
 What a KHR_animation_pointer channel drives. Pointers at a node's translation,
 rotation, scale or weights are rewritten into ordinary channels when the file is
 parsed (normalizeAnimationPointers), so they never reach this list.
 */
enum class GLTFPointerTarget {
    NodeVisibility,
    BaseColorFactor,
    EmissiveFactor,
    TextureOffset,
    TextureRotation,
    TextureScale,
    Unsupported
};

struct GLTFPointer {
    GLTFPointerTarget target = GLTFPointerTarget::Unsupported;
    int index = -1;  // node or material
};

std::vector<std::string> splitPointer(const std::string &pointer) {
    std::vector<std::string> parts;
    std::string part;
    for (size_t i = 1; i <= pointer.size(); i++) {
        if (i == pointer.size() || pointer[i] == '/') {
            parts.push_back(part);
            part.clear();
        } else {
            part.push_back(pointer[i]);
        }
    }
    return parts;
}

bool parseIndex(const std::string &s, int *out) {
    if (s.empty() || s.size() > 9) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    *out = atoi(s.c_str());
    return true;
}

std::string channelPointer(const tinygltf::AnimationChannel &channel) {
    auto ext = channel.target_extensions.find("KHR_animation_pointer");
    if (ext == channel.target_extensions.end() || !ext->second.IsObject() ||
        !ext->second.Has("pointer") || !ext->second.Get("pointer").IsString()) {
        return "";
    }
    return ext->second.Get("pointer").Get<std::string>();
}

GLTFPointer parsePointer(const std::string &pointer) {
    GLTFPointer p;
    std::vector<std::string> parts = splitPointer(pointer);
    if (parts.size() < 3 || !parseIndex(parts[1], &p.index)) {
        return p;
    }
    if (parts[0] == "nodes" && parts.size() == 5 && parts[2] == "extensions" &&
        parts[3] == "KHR_node_visibility" && parts[4] == "visible") {
        p.target = GLTFPointerTarget::NodeVisibility;
    }
    else if (parts[0] == "materials") {
        if (parts.size() == 3 && parts[2] == "emissiveFactor") {
            p.target = GLTFPointerTarget::EmissiveFactor;
        }
        else if (parts.size() == 4 && parts[2] == "pbrMetallicRoughness" && parts[3] == "baseColorFactor") {
            p.target = GLTFPointerTarget::BaseColorFactor;
        }
        else if (parts.size() == 7 && parts[2] == "pbrMetallicRoughness" && parts[3] == "baseColorTexture" &&
                 parts[4] == "extensions" && parts[5] == "KHR_texture_transform") {
            if (parts[6] == "offset") {
                p.target = GLTFPointerTarget::TextureOffset;
            } else if (parts[6] == "rotation") {
                p.target = GLTFPointerTarget::TextureRotation;
            } else if (parts[6] == "scale") {
                p.target = GLTFPointerTarget::TextureScale;
            }
        }
    }
    return p;
}

int pointerTargetWidth(GLTFPointerTarget target) {
    switch (target) {
        case GLTFPointerTarget::NodeVisibility:  return 1;
        case GLTFPointerTarget::BaseColorFactor: return 4;
        case GLTFPointerTarget::EmissiveFactor:  return 3;
        case GLTFPointerTarget::TextureOffset:   return 2;
        case GLTFPointerTarget::TextureRotation: return 1;
        case GLTFPointerTarget::TextureScale:    return 2;
        default: return 0;
    }
}

/*
 Read an accessor as floats: float components as they are, normalized integers mapped
 to [0, 1] (or [-1, 1]), other integers as their value (a visibility track is 0 or 1).
 */
bool readAccessorFloats(const tinygltf::Model &gModel, int accessorIndex, int width, std::vector<float> &out) {
    if (accessorIndex < 0 || accessorIndex >= (int) gModel.accessors.size()) {
        return false;
    }
    const tinygltf::Accessor &a = gModel.accessors[accessorIndex];
    int components = 1;
    switch (a.type) {
        case TINYGLTF_TYPE_SCALAR: components = 1; break;
        case TINYGLTF_TYPE_VEC2:   components = 2; break;
        case TINYGLTF_TYPE_VEC3:   components = 3; break;
        case TINYGLTF_TYPE_VEC4:   components = 4; break;
        default: return false;
    }
    if (width > 0 && components != width) {
        return false;
    }
    int componentSize = 0;
    switch (a.componentType) {
        case TINYGLTF_COMPONENT_TYPE_BYTE:
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:  componentSize = 1; break;
        case TINYGLTF_COMPONENT_TYPE_SHORT:
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: componentSize = 2; break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:
        case TINYGLTF_COMPONENT_TYPE_FLOAT:          componentSize = 4; break;
        default: return false;
    }
    if (a.bufferView < 0 || a.bufferView >= (int) gModel.bufferViews.size() || a.sparse.isSparse) {
        // Pointer tracks are written dense; a sparse or view-less one is skipped.
        return false;
    }
    const tinygltf::BufferView &view = gModel.bufferViews[a.bufferView];
    if (view.buffer < 0 || view.buffer >= (int) gModel.buffers.size()) {
        return false;
    }
    const tinygltf::Buffer &buffer = gModel.buffers[view.buffer];
    size_t stride = view.byteStride ? view.byteStride : (size_t) (componentSize * components);
    size_t start = view.byteOffset + a.byteOffset;
    if (a.count == 0 || start + stride * (a.count - 1) + componentSize * components > buffer.data.size()) {
        return false;
    }
    out.resize(a.count * components);
    for (size_t i = 0; i < a.count; i++) {
        const unsigned char *element = buffer.data.data() + start + stride * i;
        for (int c = 0; c < components; c++) {
            const unsigned char *src = element + c * componentSize;
            float v = 0;
            switch (a.componentType) {
                case TINYGLTF_COMPONENT_TYPE_FLOAT: { float f; memcpy(&f, src, 4); v = f; break; }
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE: { v = *src; if (a.normalized) v /= 255.0f; break; }
                case TINYGLTF_COMPONENT_TYPE_BYTE: { v = (float) (int8_t) *src; if (a.normalized) v = std::max(v / 127.0f, -1.0f); break; }
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: { uint16_t u; memcpy(&u, src, 2); v = u; if (a.normalized) v /= 65535.0f; break; }
                case TINYGLTF_COMPONENT_TYPE_SHORT: { int16_t u; memcpy(&u, src, 2); v = u; if (a.normalized) v = std::max(v / 32767.0f, -1.0f); break; }
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT: { uint32_t u; memcpy(&u, src, 4); v = (float) u; break; }
            }
            out[i * components + c] = v;
        }
    }
    return true;
}

/*
 One KHR_animation_pointer channel, read: its key times (seconds) and values, `width`
 floats per key (three times that for CUBICSPLINE: in-tangent, value, out-tangent).
 */
struct GLTFPointerTrack {
    GLTFPointer pointer;
    int width = 0;
    bool step = false;
    bool cubic = false;
    std::vector<float> times;
    std::vector<float> values;

    void sample(float t, float *out) const {
        size_t n = times.size();
        size_t keyStride = cubic ? width * 3 : width;
        size_t valueOffset = cubic ? width : 0;
        if (t <= times.front() || n == 1) {
            memcpy(out, &values[valueOffset], width * sizeof(float));
            return;
        }
        if (t >= times.back()) {
            memcpy(out, &values[(n - 1) * keyStride + valueOffset], width * sizeof(float));
            return;
        }
        size_t i = std::upper_bound(times.begin(), times.end(), t) - times.begin() - 1;
        const float *a = &values[i * keyStride + valueOffset];
        const float *b = &values[(i + 1) * keyStride + valueOffset];
        if (step) {
            memcpy(out, a, width * sizeof(float));
            return;
        }
        float span = times[i + 1] - times[i];
        float alpha = span > 1e-8f ? (t - times[i]) / span : 0;
        for (int c = 0; c < width; c++) {
            out[c] = a[c] + (b[c] - a[c]) * alpha;
        }
    }
};

/*
 The state the KHR_animation_pointer tracks of one glTF animation drive, shared by
 every copy of that animation: the nodes and materials they reach, and each animated
 material's texture transform (its parts are animated one by one).
 */
struct GLTFPointerTargets {
    std::map<int, std::weak_ptr<VRONode>> nodes;
    std::map<int, std::vector<std::weak_ptr<VROMaterial>>> materials;
    std::map<int, GLTFTextureTransform> transforms;
};

/*
 Plays the KHR_animation_pointer channels of one glTF animation: node visibility, a
 material's base color and emissive factors, and its base color texture's transform.
 One float animation runs over the clip, and each frame every track is sampled at
 that time and written to its target.
 */
class VROGLTFPointerAnimation : public VROExecutableAnimation,
                                public std::enable_shared_from_this<VROGLTFPointerAnimation> {
public:
    VROGLTFPointerAnimation(std::shared_ptr<const std::vector<GLTFPointerTrack>> tracks,
                            std::shared_ptr<GLTFPointerTargets> targets, float duration) :
        _tracks(tracks), _targets(targets), _duration(duration) {}
    virtual ~VROGLTFPointerAnimation() {}

    void setName(std::string name) { _name = name; }
    std::string getName() const { return _name; }

    std::shared_ptr<VROExecutableAnimation> copy() {
        std::shared_ptr<VROGLTFPointerAnimation> animation =
            std::make_shared<VROGLTFPointerAnimation>(_tracks, _targets, _duration);
        animation->setName(_name);
        animation->setSpeed(_speed);
        animation->setTimeOffset(_timeOffset);
        return animation;
    }

    void execute(std::shared_ptr<VRONode> node, std::function<void()> onFinished) {
        std::weak_ptr<VROGLTFPointerAnimation> weakSelf = shared_from_this();
        apply(0);

        VROTransaction::begin();
        VROTransaction::setAnimationDuration(_duration);
        VROTransaction::setAnimationTimeOffset(_timeOffset);
        VROTransaction::setAnimationSpeed(_speed);
        VROTransaction::setTimingFunction(VROTimingFunctionType::Linear);
        node->animate(std::make_shared<VROAnimationFloat>([weakSelf](VROAnimatable *const animatable, float t) {
            std::shared_ptr<VROGLTFPointerAnimation> self = weakSelf.lock();
            if (self) {
                self->apply(t);
            }
        }, 0.0f, _duration));
        VROTransaction::setFinishCallback([weakSelf, onFinished](bool terminate) {
            std::shared_ptr<VROGLTFPointerAnimation> self = weakSelf.lock();
            if (self) {
                self->_transaction.reset();
            }
            onFinished();
        });
        std::shared_ptr<VROTransaction> transaction = VROTransaction::commit();
        transaction->holdExecutableAnimation(shared_from_this());
        _transaction = transaction;
    }

    void pause() {
        std::shared_ptr<VROTransaction> transaction = _transaction.lock();
        if (transaction) {
            VROTransaction::pause(transaction);
        }
    }
    void resume() {
        std::shared_ptr<VROTransaction> transaction = _transaction.lock();
        if (transaction) {
            VROTransaction::resume(transaction);
        }
    }
    void terminate(bool jumpToEnd) {
        std::shared_ptr<VROTransaction> transaction = _transaction.lock();
        if (transaction) {
            VROTransaction::terminate(transaction, jumpToEnd);
            _transaction.reset();
        }
    }
    void setSpeed(float speed) {
        _speed = speed;
        std::shared_ptr<VROTransaction> transaction = _transaction.lock();
        if (transaction) {
            VROTransaction::setAnimationSpeed(transaction, _speed);
        }
    }
    void preload() {}
    void setDuration(float durationSeconds) { _duration = durationSeconds; }
    float getDuration() const { return _duration; }
    std::string toString() const { return "[gltf pointer: " + _name + "]"; }

private:
    std::shared_ptr<const std::vector<GLTFPointerTrack>> _tracks;
    std::shared_ptr<GLTFPointerTargets> _targets;
    float _duration;
    std::string _name;
    std::weak_ptr<VROTransaction> _transaction;

    void apply(float t) {
        std::set<int> transformsChanged;
        float v[4];
        for (const GLTFPointerTrack &track : *_tracks) {
            track.sample(t, v);
            int index = track.pointer.index;
            switch (track.pointer.target) {
                case GLTFPointerTarget::NodeVisibility: {
                    auto it = _targets->nodes.find(index);
                    std::shared_ptr<VRONode> node = it == _targets->nodes.end() ? nullptr : it->second.lock();
                    bool hidden = v[0] < 0.5f;
                    if (node && node->isHidden() != hidden) {
                        // A transaction of zero duration: the change shows at once, not faded.
                        VROTransaction::begin();
                        VROTransaction::setAnimationDuration(0);
                        node->setHidden(hidden);
                        VROTransaction::commit();
                    }
                    break;
                }
                case GLTFPointerTarget::BaseColorFactor:
                case GLTFPointerTarget::EmissiveFactor: {
                    bool base = track.pointer.target == GLTFPointerTarget::BaseColorFactor;
                    VROVector4f color(v[0], v[1], v[2], base ? v[3] : 1.0f);
                    for (const std::weak_ptr<VROMaterial> &m_w : _targets->materials[index]) {
                        std::shared_ptr<VROMaterial> m = m_w.lock();
                        if (m) {
                            (base ? m->getDiffuse() : m->getEmission()).setColorImmediate(color);
                        }
                    }
                    break;
                }
                case GLTFPointerTarget::TextureOffset: {
                    GLTFTextureTransform &tt = _targets->transforms[index];
                    tt.offset[0] = v[0]; tt.offset[1] = v[1];
                    transformsChanged.insert(index);
                    break;
                }
                case GLTFPointerTarget::TextureScale: {
                    GLTFTextureTransform &tt = _targets->transforms[index];
                    tt.scale[0] = v[0]; tt.scale[1] = v[1];
                    transformsChanged.insert(index);
                    break;
                }
                case GLTFPointerTarget::TextureRotation: {
                    _targets->transforms[index].rotation = v[0];
                    transformsChanged.insert(index);
                    break;
                }
                default:
                    break;
            }
        }
        for (int index : transformsChanged) {
            VROMatrix4f matrix = textureTransformMatrix(_targets->transforms[index]);
            for (const std::weak_ptr<VROMaterial> &m_w : _targets->materials[index]) {
                std::shared_ptr<VROMaterial> m = m_w.lock();
                if (m) {
                    m->getDiffuse().setContentsTransform(matrix);
                }
            }
        }
    }
};

// Per load (cleared by clearCachedData): KHR_animation_pointer channels by
// animation, the materials whose texture transform they animate, and every node and
// material instance built, so the channels can reach them.
std::map<int, std::vector<GLTFPointerTrack>> sPointerTracks;
std::set<int> sAnimatedTransformMaterials;
std::map<int, std::shared_ptr<VRONode>> sNodesByIndex;
std::map<int, std::vector<std::shared_ptr<VROMaterial>>> sMaterialsByIndex;
// glTF nodes whose world transform mirrors (negative determinant): their triangles wind
// the other way, so their indices are reversed when built.
std::set<int> sMirroredNodes;
bool sBuildingMirroredMesh = false;

// Collect the mirrored nodes of a scene: the sign of a world transform's determinant is
// the product of the signs of its nodes' local determinants.
void collectMirroredNodes(const tinygltf::Model &gModel, int nodeIndex, bool parentMirrored) {
    if (nodeIndex < 0 || nodeIndex >= (int) gModel.nodes.size()) {
        return;
    }
    const tinygltf::Node &n = gModel.nodes[nodeIndex];
    bool mirrored = parentMirrored;
    if (n.matrix.size() == 16) {
        const std::vector<double> &m = n.matrix;
        double det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
        mirrored = mirrored != (det < 0);
    } else if (n.scale.size() >= 3) {
        mirrored = mirrored != (n.scale[0] * n.scale[1] * n.scale[2] < 0);
    }
    if (mirrored) {
        sMirroredNodes.insert(nodeIndex);
    }
    for (int child : n.children) {
        collectMirroredNodes(gModel, child, mirrored);
    }
}

// Reverse the winding of a triangle element (swap the 2nd and 3rd index of each).
void reverseTriangleWinding(std::shared_ptr<VROGeometryElement> &element) {
    if (element->getPrimitiveType() != VROGeometryPrimitiveType::Triangle || !element->getData()) {
        return;
    }
    int bytes = element->getBytesPerIndex();
    int count = element->getPrimitiveCount() * 3;
    std::shared_ptr<VROData> data = element->getData();
    if (count <= 0 || (bytes != 2 && bytes != 4) || data->getDataLength() < count * bytes) {
        return;
    }
    std::vector<unsigned char> copy((unsigned char *) data->getData(), (unsigned char *) data->getData() + count * bytes);
    for (int t = 0; t < count; t += 3) {
        std::swap_ranges(copy.begin() + (t + 1) * bytes, copy.begin() + (t + 2) * bytes, copy.begin() + (t + 2) * bytes);
    }
    element->setData(std::make_shared<VROData>((void *) copy.data(), (int) copy.size(), VRODataOwnership::Copy));
}

}  // namespace

void VROGLTFLoader::normalizeAnimationPointers(tinygltf::Model &gModel) {
    // A KHR_animation_pointer channel at a node's transform or morph weights is an
    // ordinary channel written another way: rewrite it into one, so it goes through
    // the keyframe and skeletal paths like the rest.
    for (tinygltf::Animation &anim : gModel.animations) {
        for (tinygltf::AnimationChannel &channel : anim.channels) {
            if (channel.target_path != "pointer") {
                continue;
            }
            std::vector<std::string> parts = splitPointer(channelPointer(channel));
            int nodeIndex = -1;
            if (parts.size() == 3 && parts[0] == "nodes" && parseIndex(parts[1], &nodeIndex) &&
                nodeIndex < (int) gModel.nodes.size() &&
                (parts[2] == "translation" || parts[2] == "rotation" ||
                 parts[2] == "scale" || parts[2] == "weights")) {
                channel.target_node = nodeIndex;
                channel.target_path = parts[2];
            }
        }
    }
}

bool VROGLTFLoader::isPointerChannel(const tinygltf::AnimationChannel &channel) {
    return channel.target_path == "pointer" || channel.target_node < 0;
}

void VROGLTFLoader::processPointerChannels(const tinygltf::Model &gModel) {
    std::set<std::string> unsupported;
    for (int animIndex = 0; animIndex < (int) gModel.animations.size(); animIndex++) {
        const tinygltf::Animation &anim = gModel.animations[animIndex];
        for (const tinygltf::AnimationChannel &channel : anim.channels) {
            if (!isPointerChannel(channel)) {
                continue;
            }
            std::string pointer = channelPointer(channel);
            GLTFPointerTrack track;
            track.pointer = parsePointer(pointer);
            track.width = pointerTargetWidth(track.pointer.target);
            if (track.width == 0 || channel.sampler < 0 || channel.sampler >= (int) anim.samplers.size()) {
                unsupported.insert(pointer.empty() ? "(no pointer)" : pointer);
                continue;
            }
            bool isNode = track.pointer.target == GLTFPointerTarget::NodeVisibility;
            if (track.pointer.index >= (int) (isNode ? gModel.nodes.size() : gModel.materials.size())) {
                continue;
            }
            const tinygltf::AnimationSampler &sampler = anim.samplers[channel.sampler];
            track.step = VROStringUtil::strcmpinsensitive(sampler.interpolation, "step") ||
                         isNode;  // visibility is a boolean: it never blends
            track.cubic = VROStringUtil::strcmpinsensitive(sampler.interpolation, "cubicspline");
            if (!readAccessorFloats(gModel, sampler.input, 1, track.times) ||
                !readAccessorFloats(gModel, sampler.output, track.width, track.values) ||
                track.times.empty() ||
                track.values.size() != track.times.size() * track.width * (track.cubic ? 3 : 1)) {
                pwarn("glTF: skipping animation pointer %s, its data does not match", pointer.c_str());
                continue;
            }
            if (track.pointer.target == GLTFPointerTarget::TextureOffset ||
                track.pointer.target == GLTFPointerTarget::TextureRotation ||
                track.pointer.target == GLTFPointerTarget::TextureScale) {
                sAnimatedTransformMaterials.insert(track.pointer.index);
            }
            sPointerTracks[animIndex].push_back(std::move(track));
        }
    }
    for (const std::string &pointer : unsupported) {
        pwarn("glTF: animation pointer %s is not supported, its channels are skipped", pointer.c_str());
    }
}

void VROGLTFLoader::attachPointerAnimations(const tinygltf::Model &gModel, std::shared_ptr<VRONode> host) {
    if (sPointerTracks.empty() || !host) {
        return;
    }
    std::shared_ptr<GLTFPointerTargets> targets = std::make_shared<GLTFPointerTargets>();
    for (auto &kv : sNodesByIndex) {
        targets->nodes[kv.first] = kv.second;
    }
    for (auto &kv : sMaterialsByIndex) {
        for (auto &m : kv.second) {
            targets->materials[kv.first].push_back(m);
        }
    }
    for (int materialIndex : sAnimatedTransformMaterials) {
        targets->transforms[materialIndex] = materialTextureTransform(gModel, materialIndex);
    }

    for (auto &kv : sPointerTracks) {
        int animIndex = kv.first;
        float duration = 0;
        for (const GLTFPointerTrack &track : kv.second) {
            duration = std::max(duration, track.times.back());
        }
        std::string name = gModel.animations[animIndex].name;
        if (name.empty()) {
            name = "animation_" + VROStringUtil::toString(animIndex);
        }
        std::shared_ptr<VROGLTFPointerAnimation> animation = std::make_shared<VROGLTFPointerAnimation>(
            std::make_shared<const std::vector<GLTFPointerTrack>>(std::move(kv.second)), targets, duration);
        animation->setName(name);
        host->addAnimation(name, animation);
    }
}

static int getTypeSize(GLTFType type) {
    switch (type) {
        case GLTFType::Scalar: return 1;
        case GLTFType::Vec2: return 2;
        case GLTFType::Vec3: return 3;
        case GLTFType::Vec4: return 4;
        case GLTFType::Mat2: return 4;
        case GLTFType::Mat3: return 9;
        case GLTFType::Mat4: return 16;
        default: pabort();
    }
}

static int getComponentTypeSize(GLTFTypeComponent type) {
    switch (type) {
        case GLTFTypeComponent::Byte: return 1;
        case GLTFTypeComponent::UnsignedByte: return 1;
        case GLTFTypeComponent::Short: return 2;
        case GLTFTypeComponent::UnsignedShort: return 2;
        case GLTFTypeComponent::UnsignedInt: return 4;
        case GLTFTypeComponent::Float: return 4;
        default: pabort();
    }
}

VROGeometrySourceSemantic VROGLTFLoader::getGeometryAttribute(std::string name) {
    if (VROStringUtil::strcmpinsensitive(name, "POSITION")) {
        return VROGeometrySourceSemantic::Vertex;
    } else if (VROStringUtil::strcmpinsensitive(name, "NORMAL")) {
        return VROGeometrySourceSemantic::Normal;
    } else if (VROStringUtil::strcmpinsensitive(name, "TANGENT")) {
        return VROGeometrySourceSemantic::Tangent;
    } else if (VROStringUtil::strcmpinsensitive(name, "TEXCOORD_0")) {
        return VROGeometrySourceSemantic::Texcoord;
    } else if (VROStringUtil::strcmpinsensitive(name, "COLOR_0")) {
        return VROGeometrySourceSemantic::Color;
    } else if (VROStringUtil::strcmpinsensitive(name, "JOINTS_0")) {
        return VROGeometrySourceSemantic::BoneIndices;
    } else if (VROStringUtil::strcmpinsensitive(name, "WEIGHTS_0")) {
        return VROGeometrySourceSemantic::BoneWeights;
    } else {
        // Silently ignore additional UV sets (TEXCOORD_1..N), extra color layers,
        // and other unsupported semantics — they are valid glTF but not needed.
        bool isExtraTexcoord = (name.size() >= 9 && name.substr(0, 9) == "TEXCOORD_" &&
                                name != "TEXCOORD_0");
        bool isExtraJoints  = (name.size() >= 7 && name.substr(0, 7) == "JOINTS_"  &&
                                name != "JOINTS_0");
        bool isExtraWeights = (name.size() >= 8 && name.substr(0, 8) == "WEIGHTS_" &&
                                name != "WEIGHTS_0");
        bool isExtraColor   = (name.size() >= 6 && name.substr(0, 6) == "COLOR_"   &&
                                name != "COLOR_0");
        if (!isExtraTexcoord && !isExtraJoints && !isExtraWeights && !isExtraColor) {
            pwarn("Attempted to parse an unknown geometry attribute: %s", name.c_str());
        }
    }
    return VROGeometrySourceSemantic::Invalid;
}

bool VROGLTFLoader::getComponentType(const tinygltf::Accessor &gAccessor, GLTFTypeComponent &typeComponent) {
    switch (gAccessor.componentType) {
        case TINYGLTF_COMPONENT_TYPE_BYTE:
            typeComponent = GLTFTypeComponent::Byte;
            break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
            typeComponent = GLTFTypeComponent::UnsignedByte;
            break;
        case TINYGLTF_COMPONENT_TYPE_SHORT:
            typeComponent = GLTFTypeComponent::Short;
            break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
            typeComponent = GLTFTypeComponent::UnsignedShort;
            break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:
            typeComponent = GLTFTypeComponent::UnsignedInt;
            break;
        case TINYGLTF_COMPONENT_TYPE_FLOAT:
            typeComponent = GLTFTypeComponent::Float;
            break;
        default:
            perr("Unsupported Component type was provided to the GLTF Loader!");
            return false;
    }
    return true;
}

bool VROGLTFLoader::getComponent(const tinygltf::Accessor &gAccessor, GLTFType &type) {
    switch (gAccessor.type) {
        case TINYGLTF_TYPE_SCALAR:
            type = GLTFType::Scalar;
            break;
        case TINYGLTF_TYPE_VEC2:
            type = GLTFType::Vec2;
            break;
        case TINYGLTF_TYPE_VEC3:
            type = GLTFType::Vec3;
            break;
        case TINYGLTF_TYPE_VEC4:
            type = GLTFType::Vec4;
            break;
        case TINYGLTF_TYPE_MAT2:
            type = GLTFType::Mat2;
            break;
        case TINYGLTF_TYPE_MAT3:
            type = GLTFType::Mat3;
            break;
        case TINYGLTF_TYPE_MAT4:
            type = GLTFType::Mat4;
            break;
        default:
            perr("Unsupported Type was provided to the GLTF Loader!");
            return false;
    }
    return true;
}

bool VROGLTFLoader::getPrimitiveType(int mode, VROGeometryPrimitiveType &type) {
    switch (mode) {
        case TINYGLTF_MODE_LINE:
            type = VROGeometryPrimitiveType::Line;
            break;
        case TINYGLTF_MODE_POINTS:
            type = VROGeometryPrimitiveType::Point;
            break;
        case TINYGLTF_MODE_TRIANGLES:
            type = VROGeometryPrimitiveType::Triangle;
            break;
        case TINYGLTF_MODE_TRIANGLE_STRIP:
            type = VROGeometryPrimitiveType::TriangleStrip;
            break;
        case TINYGLTF_MODE_LINE_LOOP:
            // LINE_LOOP will be converted to Line in processVertexElement
            type = VROGeometryPrimitiveType::Line;
            break;
        case TINYGLTF_MODE_TRIANGLE_FAN:
            // TRIANGLE_FAN will be converted to Triangle in processVertexElement
            type = VROGeometryPrimitiveType::Triangle;
            break;
        default:
            perr("Unsupported GLTF primitive type provided for this model.");
            return false;
    }
    return true;
}

VROFilterMode VROGLTFLoader::getFilterMode(int mode) {
    switch(mode) {
        case TINYGLTF_TEXTURE_FILTER_NEAREST:
            return VROFilterMode::Nearest;
        case TINYGLTF_TEXTURE_FILTER_LINEAR:
            return VROFilterMode::Linear;
        case TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_NEAREST:
            // Minification filter: Nearest (pick 1 pixel from chosen mip)
            return VROFilterMode::Nearest;
        case TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_NEAREST:
            // Minification filter: Linear (blend 4 pixels from chosen mip)
            return VROFilterMode::Linear;
        case TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_LINEAR:
            // Minification filter: Nearest (pick 1 pixel from each mip, then blend)
            return VROFilterMode::Nearest;
        case TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR:
            // Minification filter: Linear (trilinear filtering)
            return VROFilterMode::Linear;
        default:
            return VROFilterMode::Linear;
    }
}

VROFilterMode VROGLTFLoader::getMipFilterMode(int mode) {
    switch(mode) {
        case TINYGLTF_TEXTURE_FILTER_NEAREST:
        case TINYGLTF_TEXTURE_FILTER_LINEAR:
            // No mipmap filtering for non-mipmap modes
            return VROFilterMode::None;
        case TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_NEAREST:
        case TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_NEAREST:
            // Mip filter: Nearest (choose closest mip level)
            return VROFilterMode::Nearest;
        case TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_LINEAR:
        case TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR:
            // Mip filter: Linear (blend between two closest mip levels)
            return VROFilterMode::Linear;
        default:
            return VROFilterMode::Linear;
    }
}

VROWrapMode VROGLTFLoader::getWrappingMode(int mode) {
    switch(mode) {
        case TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE:
            return VROWrapMode ::ClampToBorder;
        case TINYGLTF_TEXTURE_WRAP_MIRRORED_REPEAT:
            return VROWrapMode::Mirror;
        case TINYGLTF_TEXTURE_WRAP_REPEAT:
            return VROWrapMode::Repeat;
        default:
            return VROWrapMode::Repeat;
    }
}

bool VROGLTFLoader::materializeAccessorData(const tinygltf::Model &gModel,
                                             const tinygltf::Accessor &accessor,
                                             GLTFType gType,
                                             GLTFTypeComponent gTypeComponent,
                                             std::vector<unsigned char> &outputData) {
    const size_t elementSize =
        static_cast<size_t>(getTypeSize(gType) * getComponentTypeSize(gTypeComponent));
    if (elementSize == 0 ||
        accessor.count > std::numeric_limits<size_t>::max() / elementSize) {
        perr("Invalid accessor size when materializing GLTF data");
        return false;
    }

    outputData.resize(accessor.count * elementSize);
    VRO_ENGINE_METRIC_ALLOCATION(outputData.size());

    VROEngineAccessorMaterializeDesc materialize{};
    materialize.struct_size = sizeof(materialize);
    materialize.element_size = static_cast<uint32_t>(elementSize);
    materialize.element_count = static_cast<uint64_t>(accessor.count);
    materialize.sparse_index_type = VRO_ENGINE_SPARSE_INDEX_NONE;
    materialize.output = {
        outputData.data(),
        static_cast<uint64_t>(outputData.size())
    };

    if (accessor.bufferView >= 0) {
        if (accessor.bufferView >= static_cast<int>(gModel.bufferViews.size())) {
            perr("GLTF accessor references an out-of-range bufferView %d",
                 accessor.bufferView);
            return false;
        }
        const tinygltf::BufferView &baseBufferView =
            gModel.bufferViews[accessor.bufferView];
        if (baseBufferView.buffer < 0 ||
            baseBufferView.buffer >= static_cast<int>(gModel.buffers.size())) {
            perr("GLTF bufferView references an out-of-range buffer %d",
                 baseBufferView.buffer);
            return false;
        }
        const tinygltf::Buffer &baseBuffer =
            gModel.buffers[baseBufferView.buffer];
        if (baseBufferView.byteOffset > baseBuffer.data.size() ||
            accessor.byteOffset >
                baseBuffer.data.size() - baseBufferView.byteOffset) {
            perr("GLTF accessor base offset exceeds its buffer");
            return false;
        }
        const size_t baseOffset =
            baseBufferView.byteOffset + accessor.byteOffset;
        materialize.base_stride = baseBufferView.byteStride != 0
            ? static_cast<uint64_t>(baseBufferView.byteStride)
            : static_cast<uint64_t>(elementSize);
        materialize.base_data = baseBuffer.data.data() + baseOffset;
        materialize.base_length =
            static_cast<uint64_t>(baseBuffer.data.size() - baseOffset);
    }

    if (accessor.sparse.isSparse) {
        const tinygltf::Sparse &sparse = accessor.sparse;

        if (sparse.indices.bufferView < 0 ||
            sparse.indices.bufferView >=
                static_cast<int>(gModel.bufferViews.size()) ||
            sparse.values.bufferView < 0 ||
            sparse.values.bufferView >=
                static_cast<int>(gModel.bufferViews.size())) {
            perr("Sparse accessor references an out-of-range bufferView");
            return false;
        }

        const tinygltf::BufferView &indicesView =
            gModel.bufferViews[sparse.indices.bufferView];
        const tinygltf::BufferView &valuesView =
            gModel.bufferViews[sparse.values.bufferView];

        if (indicesView.buffer < 0 ||
            indicesView.buffer >= static_cast<int>(gModel.buffers.size()) ||
            valuesView.buffer < 0 ||
            valuesView.buffer >= static_cast<int>(gModel.buffers.size())) {
            perr("Sparse accessor references an out-of-range buffer");
            return false;
        }

        const tinygltf::Buffer &indicesBuffer =
            gModel.buffers[indicesView.buffer];
        const tinygltf::Buffer &valuesBuffer =
            gModel.buffers[valuesView.buffer];

        if (indicesView.byteOffset > indicesBuffer.data.size() ||
            sparse.indices.byteOffset >
                indicesBuffer.data.size() - indicesView.byteOffset ||
            valuesView.byteOffset > valuesBuffer.data.size() ||
            sparse.values.byteOffset >
                valuesBuffer.data.size() - valuesView.byteOffset) {
            perr("Sparse accessor offset exceeds its buffer");
            return false;
        }

        switch (sparse.indices.componentType) {
            case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
                materialize.sparse_index_type =
                    VRO_ENGINE_SPARSE_INDEX_UINT8;
                break;
            case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
                materialize.sparse_index_type =
                    VRO_ENGINE_SPARSE_INDEX_UINT16;
                break;
            case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:
                materialize.sparse_index_type =
                    VRO_ENGINE_SPARSE_INDEX_UINT32;
                break;
            default:
                perr("Invalid sparse indices component type");
                return false;
        }

        const size_t indicesOffset =
            indicesView.byteOffset + sparse.indices.byteOffset;
        const size_t valuesOffset =
            valuesView.byteOffset + sparse.values.byteOffset;

        materialize.sparse_count =
            static_cast<uint64_t>(sparse.count);
        materialize.sparse_indices =
            indicesBuffer.data.data() + indicesOffset;
        materialize.sparse_indices_length =
            static_cast<uint64_t>(
                indicesBuffer.data.size() - indicesOffset);
        materialize.sparse_values =
            valuesBuffer.data.data() + valuesOffset;
        materialize.sparse_values_length =
            static_cast<uint64_t>(
                valuesBuffer.data.size() - valuesOffset);
    }

    if (viro_engine_accessor_materialize_selected(&materialize) !=
        VRO_ENGINE_STATUS_OK) {
        perr("Failed to materialize GLTF accessor through selected engine backend");
        return false;
    }

    if (materialize.base_data != nullptr) {
        VRO_ENGINE_METRIC_COPY(accessor.count * elementSize);
    }
    if (materialize.sparse_count != 0) {
        VRO_ENGINE_METRIC_COPY(materialize.sparse_count * elementSize);
    }
    return true;
}

void VROGLTFLoader::loadGLTFFromResource(std::string gltfManifestFilePath, const std::map<std::string, std::string> overwriteResourceMap,
                                         VROResourceType resourceType, std::shared_ptr<VRONode> rootNode, bool isGLTFBinary,
                                         std::shared_ptr<VRODriver> driver, std::function<void(std::shared_ptr<VRONode>, bool)> onFinish) {
      // First, retrieve the main GLTF 'json manifest' file (either .gltf or .glb)
      VROModelIOUtil::retrieveResourceAsync(gltfManifestFilePath, resourceType,
                                            [gltfManifestFilePath, overwriteResourceMap, isGLTFBinary, rootNode, driver, onFinish]
                                            (std::string cachedFilePath, bool isTemp) {
                // Then use TinyGltf to parse the GTLF structure, and corresponding auxiliary resource files.
                VROPlatformDispatchAsyncBackground([gltfManifestFilePath, overwriteResourceMap, isGLTFBinary, cachedFilePath, rootNode, driver, onFinish] {
                    VRO_ENGINE_METRIC_SCOPE_TIMER(gltfLoadTimer);
                    tinygltf::Model gModel;
                    tinygltf::TinyGLTF gLoader;
                    std::string err;

                    // If we've successfully retrieved the GLTF Manifest, start parsing the file with tinyGLTF.
                    // glTF 2.0 requires only `asset`: a file with a camera and no mesh has no
                    // accessors or buffers, and one may hold no scene at all. tinygltf
                    // requires every section unless told otherwise.
                    bool ret = false;
                    if (isGLTFBinary) {
                        ret = gLoader.LoadBinaryFromFile(&gModel, &err, cachedFilePath, overwriteResourceMap,
                                                         tinygltf::NO_REQUIRE);
                    } else {
                        ret = gLoader.LoadASCIIFromFile(&gModel, &err, cachedFilePath, gltfManifestFilePath, overwriteResourceMap,
                                                        tinygltf::NO_REQUIRE);
                    }

                    // Fail fast if any errors were encountered.
                    if (!err.empty()) {
                        pwarn("Error when parsing GTLF manifest: %s", err.c_str());
                        onFinish(nullptr, false);
                        return;
                    }

                    if (!ret) {
                        pwarn("Failed to parse glTF manifest.");
                        onFinish(nullptr, false);
                        return;
                    }

                    // Ensure that we are only processing GLTF 2.0 models.
                    std::string version = gModel.asset.version;
                    if (VROStringUtil::toFloat(version) < 2) {
                        pwarn("Error parsing GLTF model: Only GLTF 2.0 models are supported!");
                        onFinish(nullptr, false);
                        return;
                    }

                    // Once the manifest has been parsed, start constructing our Viro 3D Model.
                    // The model is moved into a shared_ptr the lambda shares, not captured by
                    // value: a by-value capture copied every buffer and image in the file, and
                    // being const it was copied again into the std::function. On WASM, where
                    // the dispatch is synchronous, those copies sat beside the original and
                    // tripled a large GLB's footprint at exactly the moment it peaked.
                    normalizeAnimationPointers(gModel);
                    std::shared_ptr<const tinygltf::Model> modelPtr =
                        std::make_shared<tinygltf::Model>(std::move(gModel));
                    VROPlatformDispatchAsyncRenderer([rootNode, modelPtr, driver, onFinish] {
                        const tinygltf::Model &model = *modelPtr;

                        // Everything from here to the second clearCachedData() builds one
                        // model through the static caches of this class. One rendering
                        // thread runs these tasks one after another, but a process can
                        // have two (two views alive at once, as when one activity is
                        // finishing while the next starts), and two loads sharing the
                        // caches build each other's buffers and skins. The lock ends
                        // before injectGLTF, which calls out to the caller.
                        std::unique_lock<std::mutex> loadLock(sLoadMutex);
                        clearCachedData();

                        // Process and cache skinner and skeletal data needed for skeletal animation
                        // and skinner geometry to be set later on our nodes.
                        if (!processSkinner(model)) {
                            perr("Error when processing the skinner of GLTF model!");
                            clearCachedData();
                            loadLock.unlock();
                            onFinish(nullptr, false);
                            return;
                        }

                        // Now generate our KeyFrame and skeletal animations and cache them to be
                        // set later on our nodes (when we iterate through the scene hierarchy).
                        if (!processAnimations(model)) {
                            pwarn("Error when processing animation data of the GLTF model!");
                            clearCachedData();
                            loadLock.unlock();
                            onFinish(nullptr, false);
                            return;
                        }

                        // Finally, iterate through gLTF model data and build out our VRONodes that
                        // represent our 3D Model scene, setting cached animations / skinners on
                        // those nodes along the way.
                        bool success = true;
                        std::shared_ptr<VRONode> gltfRootNode = std::make_shared<VRONode>();

                        // Per glTF 2.0 spec: if defaultScene is specified, load only that scene.
                        // Otherwise, load all scenes in the file.
                        if (model.defaultScene >= 0 && model.defaultScene < model.scenes.size()) {
                            // Load only the default scene
                            const tinygltf::Scene &gScene = model.scenes[model.defaultScene];
                            if (!processScene(model, gltfRootNode, gScene, driver)) {
                                success = false;
                            }
                            pinfo("Loaded default scene '%s' (index %d)", gScene.name.c_str(), model.defaultScene);
                        } else {
                            // No default scene specified, load all scenes
                            for (size_t i = 0; i < model.scenes.size(); i++) {
                                const tinygltf::Scene &gScene = model.scenes[i];
                                if (!processScene(model, gltfRootNode, gScene, driver)) {
                                    success = false;
                                    break;
                                }
                            }
                        }

                        // KHR_animation_pointer channels drive nodes and materials across the
                        // whole model: their animations go on the (first) scene node, where
                        // a recursive animation lookup from the model's root finds them.
                        if (success && !gltfRootNode->getChildNodes().empty()) {
                            attachPointerAnimations(model, gltfRootNode->getChildNodes().front());
                        }

                        for (auto &skeletonPair : _skinIndexToSkeleton) {
                            std::shared_ptr<VROSkinner> skin = _skinMap[skeletonPair.first];
                            skeletonPair.second->setSkinnerRootNode(skin->getSkinnerNode());
                        }

                        // Inject bind-pose reset animations for any (node, animationName) pair
                        // where the node has some animations but not this one. Without this,
                        // switching animations leaves non-driven joint nodes at their previous
                        // animation's final pose, causing visible mesh disassembly.
                        injectBindPoseAnimations();

                        // Clean up our cached resources. The built nodes own what they need.
                        clearCachedData();
                        loadLock.unlock();

                        // Once we have processed the model, injected it into the scene.
                        injectGLTF(success ? gltfRootNode : nullptr, rootNode, driver, onFinish);
                    });
                });
            },
            [gltfManifestFilePath, rootNode, onFinish]() {
                // Else if we have failed to retrieve the GTLF file, notify delegates on failure
                perr("Failed to retrieve GTLF file: %s", gltfManifestFilePath.c_str());
                onFinish(rootNode, false);
            });
}

void VROGLTFLoader::clearCachedData() {
    _dataCache.clear();
    _textureCache.clear();
    _skinIndexToSkeleton.clear();
    _skinIndexToJointNodeIndex.clear();
    _skinIndexToJointChildJoints.clear();
    _skinMap.clear();
    _nodeKeyFrameAnims.clear();
    _skinSkeletalAnims.clear();
    _skinIndexToSkeletonRootJoint.clear();
    _meshBoneIndices.clear();
    _meshBoneWeights.clear();
    _nodeParentMap.clear();
    _skinMeshAncestors.clear();
    _nodeGLTFMap.clear();
    _nodeBindPos.clear();
    _nodeBindScale.clear();
    _nodeBindRot.clear();
    sPointerTracks.clear();
    sAnimatedTransformMaterials.clear();
    sNodesByIndex.clear();
    sMaterialsByIndex.clear();
    sMirroredNodes.clear();
    sBuildingMirroredMesh = false;
}

void VROGLTFLoader::injectBindPoseAnimations() {
    // Collect all unique animation names present anywhere in the model.
    std::set<std::string> allAnimNames;
    for (auto &nodePair : _nodeKeyFrameAnims) {
        for (auto &animPair : nodePair.second) {
            for (auto &anim : animPair.second) {
                allAnimNames.insert(anim->getName());
            }
        }
    }
    if (allAnimNames.empty()) {
        return;
    }

    // For each node that participates in at least one animation, inject a single-frame
    // bind-pose animation for every animation name it's missing.
    // When animation B starts, VRONode::getAnimation("B", true) collects B animations from
    // all descendants. Nodes that have no "B" animation contribute nothing and retain their
    // final pose from the previous animation — causing visible mesh disassembly (e.g. the
    // head "floating" upward). These injected animations snap those nodes to their GLTF
    // default TRS at the start of B, matching how Three.js / Babylon.js handle clip switching.
    for (auto &nodePair : _nodeGLTFMap) {
        int nodeIndex = nodePair.first;
        std::shared_ptr<VRONode> node = nodePair.second;

        // Collect animation names this node already has.
        std::set<std::string> nodeAnimNames;
        auto it = _nodeKeyFrameAnims.find(nodeIndex);
        if (it != _nodeKeyFrameAnims.end()) {
            for (auto &animPair : it->second) {
                for (auto &anim : animPair.second) {
                    nodeAnimNames.insert(anim->getName());
                }
            }
        }

        VROVector3f bindPos   = _nodeBindPos[nodeIndex];
        VROVector3f bindScale = _nodeBindScale[nodeIndex];
        VROQuaternion bindRot = _nodeBindRot[nodeIndex];

        for (const std::string &animName : allAnimNames) {
            if (nodeAnimNames.count(animName)) {
                continue;
            }
            // Single keyframe at t=0 with the node's default GLTF TRS.
            // VROMathInterpolateKeyFrameVector3f returns outputs.front() when input < inputs.front(),
            // and outputs.back() when input >= inputs.back(). With one keyframe at t=0, any
            // normalized t in [0,1] satisfies t >= 0 → always returns bindPose. Duration of 0.001s
            // makes it finish almost instantly without blocking the compound animation's length.
            std::vector<std::unique_ptr<VROKeyframeAnimationFrame>> frames;
            std::unique_ptr<VROKeyframeAnimationFrame> frame(new VROKeyframeAnimationFrame());
            frame->time        = 0.0f;
            frame->translation = bindPos;
            frame->scale       = bindScale;
            frame->rotation    = bindRot;
            frames.push_back(std::move(frame));

            auto bindAnim = std::make_shared<VROKeyframeAnimation>(
                frames, 0.001f, true, true, true, false);
            bindAnim->setName(animName);
            node->addAnimation(animName, bindAnim);
        }
    }
}

bool VROGLTFLoader::processSkinner(const tinygltf::Model &model) {
    if (model.skins.size() == 0) {
        return true;
    }

    // Build a parent-node lookup used later to walk up non-skin ancestor chains
    // when computing world transforms for skins whose root joint is not at the scene root.
    _nodeParentMap.clear();
    for (int ni = 0; ni < (int)model.nodes.size(); ni++) {
        for (int childIdx : model.nodes[ni].children) {
            _nodeParentMap[childIdx] = ni;
        }
    }

    // Build _skinMeshAncestors: for each skin, record the ancestor node indices of the mesh
    // node that references that skin (gNode.skin == skinIndex). These ancestors are already
    // applied by Viro's renderer as the mesh node's modelMatrix and must NOT be included in
    // the non-skin ancestor walk in processSkeletalTransformsForFrame.
    _skinMeshAncestors.clear();
    for (int ni = 0; ni < (int)model.nodes.size(); ni++) {
        int skinIdx = model.nodes[ni].skin;
        if (skinIdx < 0) continue;
        int cur = ni;
        while (_nodeParentMap.count(cur)) {
            cur = _nodeParentMap[cur];
            _skinMeshAncestors[skinIdx].insert(cur);
        }
    }

    // Create a map of all known joints used for building a tree of the
    // skeletal bones in this model.
    std::map<int, std::map<int,int>> skinIndexToNodeJointIndexes;
    for (int skinIndex = 0; skinIndex < model.skins.size(); skinIndex ++) {
        tinygltf::Skin skin = model.skins[skinIndex];

        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            int nodeIndexOfJoint = skin.joints[jointIndex];
            skinIndexToNodeJointIndexes[skinIndex][nodeIndexOfJoint] = jointIndex;
            _skinIndexToJointNodeIndex[skinIndex][jointIndex] = nodeIndexOfJoint;
        }
    }

    // Construct _skinIndexToJointChildJoints and skinIndexToJointParentJoint mappings
    // respectively - these effectively maps out the joints within the skeletal tree
    // by keeping track of a joint's pointer to both child and parent joints.
    std::map<int, std::map<int, int>> skinIndexToJointParentJoint;
    for (int skinIndex = 0; skinIndex < model.skins.size(); skinIndex ++) {
        tinygltf::Skin skin = model.skins[skinIndex];
        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {

            // Grab the node index corresponding to this joint.
            int nodeIndex = _skinIndexToJointNodeIndex[skinIndex][jointIndex];

            // A joint's parent joint is its nearest ancestor that is a joint of this skin.
            // It need not be the joint's direct parent: glTF allows other nodes between
            // two joints (a rig may animate an intermediate node per joint).
            int ancestor = nodeIndex;
            while (_nodeParentMap.count(ancestor)) {
                ancestor = _nodeParentMap[ancestor];
                auto parentJoint = skinIndexToNodeJointIndexes[skinIndex].find(ancestor);
                if (parentJoint != skinIndexToNodeJointIndexes[skinIndex].end()) {
                    _skinIndexToJointChildJoints[skinIndex][parentJoint->second].push_back(jointIndex);
                    skinIndexToJointParentJoint[skinIndex][jointIndex] = parentJoint->second;
                    break;
                }
            }
        }

        /*
         A joint whose node parent is not itself a joint never lands in
         skinIndexToJointParentJoint — Rigify-style exports hang DEF joints
         under ORG-/MCH- control nodes — and the construction loop below reads
         the map with operator[], which silently parents every such joint to
         joint 0. That orphans real hierarchies (eyes, shoulders, finger
         roots…) onto an arbitrary bone, so recursive bone writes carry the
         wrong children.
         Recover the true parent two ways: the nearest node ancestor that is
         itself a joint, else the first ORG-/MCH- ancestor whose DEF- twin is
         a joint (an eye reaches the head through ORG-spine.006). Anything
         left is rootless.
        */
        std::map<std::string, int> jointNameToIndex;
        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            jointNameToIndex[model.nodes[skin.joints[jointIndex]].name] = jointIndex;
        }
        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            if (skinIndexToJointParentJoint[skinIndex].count(jointIndex) != 0) {
                continue;
            }
            int resolvedParent = -1;
            int cursor = _skinIndexToJointNodeIndex[skinIndex][jointIndex];
            while (_nodeParentMap.count(cursor) && resolvedParent < 0) {
                cursor = _nodeParentMap[cursor];
                auto direct = skinIndexToNodeJointIndexes[skinIndex].find(cursor);
                if (direct != skinIndexToNodeJointIndexes[skinIndex].end()) {
                    resolvedParent = direct->second;
                    break;
                }
                const std::string &ancestorName = model.nodes[cursor].name;
                for (const std::string &prefix : {std::string("ORG-"), std::string("MCH-")}) {
                    if (ancestorName.compare(0, prefix.size(), prefix) != 0) {
                        continue;
                    }
                    auto twin = jointNameToIndex.find("DEF-" + ancestorName.substr(prefix.size()));
                    if (twin != jointNameToIndex.end() && twin->second != jointIndex) {
                        resolvedParent = twin->second;
                        break;
                    }
                }
            }
            if (resolvedParent >= 0) {
                skinIndexToJointParentJoint[skinIndex][jointIndex] = resolvedParent;
            }
        }

        /*
         A recovered parent chain could theoretically form a cycle across
         joints (DEF-A resolving to DEF-B through ORG-B while DEF-B resolves
         to DEF-A). Recursive bone writes walk getParentIndex() and would
         never terminate, so break any cycle at its closing edge.
        */
        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            std::set<int> seen;
            int cursor = jointIndex;
            while (seen.insert(cursor).second) {
                auto parentEntry = skinIndexToJointParentJoint[skinIndex].find(cursor);
                if (parentEntry == skinIndexToJointParentJoint[skinIndex].end()) {
                    break;
                }
                if (parentEntry->second == jointIndex) {
                    skinIndexToJointParentJoint[skinIndex].erase(cursor);
                    break;
                }
                cursor = parentEntry->second;
            }
        }

        // Save a reference to the root: the skeleton node when it is a joint, else the
        // first joint (skin.skeleton may name a common ancestor that is not a joint).
        int nodeIndexOfSkeleton = skin.skeleton;
        auto skeletonJoint = skinIndexToNodeJointIndexes[skinIndex].find(nodeIndexOfSkeleton);
        if (nodeIndexOfSkeleton >= 0 && skeletonJoint != skinIndexToNodeJointIndexes[skinIndex].end()) {
            _skinIndexToSkeletonRootJoint[skinIndex] = skeletonJoint->second;
        } else {
            // Else grab the first item in the joint list and treat it as the root node.
            _skinIndexToSkeletonRootJoint[skinIndex] = 0;
        }
    }

    // Finally, use the joint tree to construct our VROSkeleton and VROSkinners.
    for (int skinIndex = 0; skinIndex < model.skins.size(); skinIndex ++) {
        tinygltf::Skin skin = model.skins[skinIndex];

        // Process the vec of inverse bind transforms (in the order of specific joints in the gLTF file).
        std::vector<VROMatrix4f> invBindTransformsOut;
        if (!processSkinnerInverseBindData(model, model.skins[skinIndex], invBindTransformsOut)) {
            pwarn("Failed to process Skinner");
            return false;
        }

        std::vector<std::shared_ptr<VROBone>> bones;
        int rootJoint = _skinIndexToSkeletonRootJoint[skinIndex];
        
        // Create a vec hiearachy of bones, starting at the root bone.
        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            // find(), not operator[]: a joint with no recovered parent is
            // rootless (-1), not a child of joint 0.
            auto parentEntry = skinIndexToJointParentJoint[skinIndex].find(jointIndex);
            int parentJointIndex = parentEntry != skinIndexToJointParentJoint[skinIndex].end()
                ? parentEntry->second : -1;
            if (jointIndex == rootJoint && skin.skeleton >= 0) {
                parentJointIndex = -1;
            }

            // Extract the bone's local transform from the corresponding glTF node so that
            // non-animated joints hold their rest-pose and layered skeletal animations work.
            int jointNodeIndex = _skinIndexToJointNodeIndex[skinIndex][jointIndex];
            VROMatrix4f localTransform = getTransformOfNode(model, jointNodeIndex);
            VROMatrix4f boneSpaceBindTransform = invBindTransformsOut[jointIndex];

            // Use the glTF node name when available; fall back to index-based name.
            std::string nodeName = model.nodes[jointNodeIndex].name;
            std::string name = nodeName.empty()
                ? "BoneIndex_" + VROStringUtil::toString(jointIndex)
                : nodeName;

            std::shared_ptr<VROBone> bone = std::make_shared<VROBone>(jointIndex,
                                                                      parentJointIndex,
                                                                      name,
                                                                      localTransform,
                                                                      boneSpaceBindTransform);
            bones.push_back(bone);
        }
        std::shared_ptr<VROSkeleton> skeleton = std::make_shared<VROSkeleton>(bones);
        _skinIndexToSkeleton[skinIndex] = skeleton;
        _skinMap[skinIndex] = std::shared_ptr<VROSkinner>(new VROSkinner(skeleton,
                                                   VROMatrix4f(),
                                                   invBindTransformsOut,
                                                   nullptr,
                                                   nullptr));
    }
    return true;
}

bool VROGLTFLoader::processAnimations(const tinygltf::Model &model) {
    if (model.animations.size() == 0) {
        return true;
    }

    /*
     In gLTF, model.animations contain an array of gLTF animations, and a single gLTF animation
     contains an array of gLTF "channels". A channel targets a node with the time and raw
     animation data. As such, we'll need to convert a single gLTF channel into a
     VROKeyframeAnimation to be then applied onto a node.

     Thus, we need to group gLTF animation data for easier parsing. We group as follows:
     - Map a gLTF animation to its corresponding node index.
     - And for each node index, map a vec of channels.

     This results in:
     <nodeIndex, <animationIndex, vec<channelIndexes>> nodeToAnimDataMap
    */

    // KHR_animation_pointer channels (materials, node visibility) are read apart: they
    // target no node, and become their own animations once the model is built.
    processPointerChannels(model);

    std::map<int, std::map<int, std::vector<int>>> nodeToAnimDataMap;
    std::map<int, std::set<int>> animToNodeIndexMap;
    for (int animIndex = 0; animIndex < model.animations.size(); animIndex++) {
        const tinygltf::Animation &anim = model.animations[animIndex];

        // For each animation, grab the targeted node and its animation channel data.
        for (int cIndex = 0; cIndex < anim.channels.size(); cIndex++) {
            const tinygltf::AnimationChannel &channel = anim.channels[cIndex];
            if (isPointerChannel(channel)) {
                continue;
            }
            nodeToAnimDataMap[channel.target_node][animIndex].push_back(cIndex);

            // Also save a reverse map of anim to nodeIndexes for skeletal animation processing.
            animToNodeIndexMap[animIndex].insert(channel.target_node);
        }
    }

    // Group all the node indexes associated with a given skin to be used for
    // skeletal animation processing.
    // A skin's pose depends on its joints and on every ancestor of a joint short of the
    // skinned mesh's own ancestors (the renderer applies those): an animation on any of
    // them moves the skin. Rigs that animate a node above each joint rely on this.
    std::map<int, std::set<int>> skinToNodeMap;
    for (int skinIndex = 0; skinIndex < model.skins.size(); skinIndex ++) {
        const tinygltf::Skin &skin = model.skins[skinIndex];
        for (int jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            int node = skin.joints[jointIndex];
            skinToNodeMap[skinIndex].insert(node);
            while (_nodeParentMap.count(node)) {
                node = _nodeParentMap[node];
                if (_skinMeshAncestors.count(skinIndex) && _skinMeshAncestors[skinIndex].count(node)) {
                    break;
                }
                skinToNodeMap[skinIndex].insert(node);
            }
        }
    }

    // For each animation, determine if it is a skeletalAnimation (gLTF doesn't tell us).
    // An animation is skeletal if it targets ANY node that belongs to a skin.
    // A single glTF animation may drive multiple skins (e.g. a character body + visor),
    // so we accumulate ALL matching skins rather than keeping only the last one.
    std::map<int, std::vector<std::pair<int, std::vector<int>>>> skeletalAnimToSkinToNodeMap;
    // By entry, not by index: an animation made only of KHR_animation_pointer channels
    // has no entry, and indexing 0..size() would then skip the last animations.
    for (auto &animNodes : animToNodeIndexMap) {
        int animIndex = animNodes.first;
        for (int skinIndex = 0; skinIndex < (int)skinToNodeMap.size(); skinIndex++) {
            std::vector<int> animatedSkeletalJoint;
            for (auto i : skinToNodeMap[skinIndex]) {
                for (auto x : animNodes.second) {
                    if (i == x) {
                        animatedSkeletalJoint.push_back(i);
                    }
                }
            }
            if (animatedSkeletalJoint.size() > 0) {
                skeletalAnimToSkinToNodeMap[animIndex].push_back(
                    std::make_pair(skinIndex, animatedSkeletalJoint));
            }
        }
    }

    // For each animation channel in the gltf model, convert them into VROKeyframeAnimations
    // and cache them in _nodeKeyFrameAnims to be later set on a VRONode.
    if (!processKeyFrameAnimations(model, nodeToAnimDataMap)) {
        perr("Error when parsing key frame animations");
        return false;
    }

    // Finally also process skeletal animations, if any.
    processSkeletalAnimation(model, skeletalAnimToSkinToNodeMap);
    return true;
}

bool VROGLTFLoader::processKeyFrameAnimations(const tinygltf::Model &model,
                                             std::map<int, std::map<int, std::vector<int>>> &animatedNodes) {
    // First, iterate through all the affected animated nodes.
    for (auto const& animNode : animatedNodes) {
        std::map<int, std::vector<int>> animations = animNode.second;
        int nodeIndex = animNode.first;
        
        // Then iterate through all the animations for this node.
        for (auto const &anim : animations) {
            int animationIndex = anim.first;
            std::vector<int> channelsData = anim.second;

            // Then iterate through all the channel data for this animation
            // and create a corresponding VROKeyframeAnimation. Note that
            // we need to create a Keyframe animation for each channel as
            // they may have different sampler time durations.
            for (int channelIndex : channelsData) {
                std::shared_ptr<VROKeyframeAnimation> animation
                                    = convertChannelToKeyFrameAnimation(model,
                                                                        model.animations[animationIndex],
                                                                        channelIndex);
                if (animation == nullptr) {
                    return false;
                }

                // If no animation is given, set a default one with an index reference.
                std::string name = model.animations[anim.first].name;
                if (name.size() == 0) {
                    name = "animation_" + VROStringUtil::toString(animationIndex);
                }
                animation->setName(name);
                _nodeKeyFrameAnims[nodeIndex][anim.first].push_back(animation);
            }
        }
    }

    return true;
}

std::shared_ptr<VROKeyframeAnimation> VROGLTFLoader::convertChannelToKeyFrameAnimation(
        const tinygltf::Model &gModel,
        const tinygltf::Animation &anim,
        int targetedChannel) {
    // Process input key frames first to create our vector of KeyFrameAnimationFrames to populate
    // with animation data like Position, Rotation, Scaling.
    std::vector<std::unique_ptr<VROKeyframeAnimationFrame>> frames;
    tinygltf::AnimationChannel inputChannel = anim.channels[targetedChannel];
    tinygltf::AnimationSampler inputSampler = anim.samplers[inputChannel.sampler];
    if (!processRawChannelData(gModel, kVROGLTFInputSamplerKey, inputChannel.target_node, inputSampler, frames)) {
        return nullptr;
    }

    if (frames.size() == 0) {
        perror("Unable to properly parse Animation frames");
        return nullptr;
    }

    // Set the total duration of this keyframe animation, in seconds
    float duration = frames.back()->time;

    // Normalize the input key frame time to [0, 1] (expected by Viro's animation
    // system). Guard against a zero/negative duration: a channel with a single
    // keyframe (or all-zero input times) is legal glTF, and dividing by it would
    // yield NaN/inf frame times. Those later poison std::sort() in
    // resampleSkeletalChannelsToCommonGrid (NaN breaks strict-weak-ordering ->
    // heap out-of-bounds -> SIGSEGV). Leave the times at 0 in that case.
    if (duration > 1e-8f) {
        for (int i = 0; i < frames.size(); i++) {
            frames[i]->time = frames[i]->time / duration;
        }
    } else {
        for (int i = 0; i < frames.size(); i++) {
            frames[i]->time = 0.0f;
        }
    }

    // Grab the channel object from the given index, and process it's raw buffered data
    // into translation, scale or rotation for this keyframe animation.
    bool hasTranslation = false;
    bool hasRotation = false;
    bool hasScale = false;
    bool hasMorphWeights = false;
    tinygltf::AnimationChannel channel = anim.channels[targetedChannel];
    tinygltf::AnimationSampler gSampler = anim.samplers[channel.sampler];
    // Pass duration so processRawChannelData can scale CUBICSPLINE tangents correctly.
    if (!processRawChannelData(gModel, channel.target_path, channel.target_node, gSampler, frames, duration)) {
        perr("Failed to process channel index %s for gltf model!", channel.target_path.c_str());
        return nullptr;
    }

    if (VROStringUtil::strcmpinsensitive(channel.target_path, "translation")) {
        hasTranslation = true;
    } else if (VROStringUtil::strcmpinsensitive(channel.target_path, "scale")) {
        hasScale = true;
    } else if (VROStringUtil::strcmpinsensitive(channel.target_path, "rotation")) {
        hasRotation = true;
    }  else if (VROStringUtil::strcmpinsensitive(channel.target_path, "weights")) {
        hasMorphWeights = true;
    }

    // Determine the interpolation timing function type from the glTF sampler.
    // CUBICSPLINE is pre-baked into dense linear keyframes in processRawChannelData,
    // so it is handled as Linear here.
    VROTimingFunctionType timingType = VROTimingFunctionType::Linear;
    if (VROStringUtil::strcmpinsensitive(gSampler.interpolation, "step")) {
        timingType = VROTimingFunctionType::Step;
    }

    return std::make_shared<VROKeyframeAnimation>(frames, duration, hasTranslation, hasRotation, hasScale, hasMorphWeights, timingType);
}

bool VROGLTFLoader::processRawChannelData(const tinygltf::Model &gModel,
                                          std::string channelProperty,
                                          int channelTarget,
                                          const tinygltf::AnimationSampler &channelSampler,
                                          std::vector<std::unique_ptr<VROKeyframeAnimationFrame>> &framesOut,
                                          float animDuration) {
    // Support LINEAR, STEP, and CUBICSPLINE interpolation types.
    // CUBICSPLINE output is pre-baked into dense linear keyframes via Hermite interpolation.
    bool isCubicSpline = VROStringUtil::strcmpinsensitive(channelSampler.interpolation, "cubicspline");
    if (!VROStringUtil::strcmpinsensitive(channelSampler.interpolation, "linear") &&
        !VROStringUtil::strcmpinsensitive(channelSampler.interpolation, "step") &&
        !isCubicSpline) {
        pwarn("Unknown animation interpolation type: %s", channelSampler.interpolation.c_str());
        return false;
    }

    // Grab the accessor that maps to a bufferView through which to access the data buffer
    // representing this channel's raw data.
    int accessorIndex = channelSampler.output;
    if (VROStringUtil::strcmpinsensitive(channelProperty, kVROGLTFInputSamplerKey)) {
        accessorIndex = channelSampler.input;
    }
    const tinygltf::Accessor &gDataAcessor = gModel.accessors[accessorIndex];
    GLTFTypeComponent gTypeComponent;
    GLTFType gType;
    if (!getComponentType(gDataAcessor, gTypeComponent) || !getComponent(gDataAcessor, gType)) {
        perr("Invalid Animation channel data provided!");
        return false;
    }

    // Since GLTF does not tell us which primitive the morph targets belong to,
    // we always grab the targets of the first primitive from the target node's mesh.
    int numberOfMorphTargets = 0;
    if (VROStringUtil::strcmpinsensitive(channelProperty, "weights")) {
        int meshIndex = gModel.nodes[channelTarget].mesh;
        if (gModel.meshes[meshIndex].primitives.size() <= 0) {
            perr("Missing morph targets needed for animation!");
            return false;
        }
        
        // Always assume that all primitives have the same amount of targets.
        numberOfMorphTargets = (int) gModel.meshes[meshIndex].primitives.front().targets.size();
    }

    // Calculate the byte stride size if none is provided from the BufferView.
    const tinygltf::BufferView &gIndiceBufferView = gModel.bufferViews[gDataAcessor.bufferView];
    size_t bufferViewStride = gIndiceBufferView.byteStride;
    if (bufferViewStride == 0) {
        int sizeOfSingleElement = getTypeSize(gType) * getComponentTypeSize(gTypeComponent);
        bufferViewStride = sizeOfSingleElement;
    }

    // Determine offsets and data sizes representing the 'window of data' in the buffer
    size_t elementCount = gDataAcessor.count;
    size_t dataOffset = gDataAcessor.byteOffset + gIndiceBufferView.byteOffset;
    size_t dataLength = elementCount * bufferViewStride;

    if (VROStringUtil::strcmpinsensitive(channelProperty, kVROGLTFInputSamplerKey)) {
        // A kVROGLTFInputSamplerKey channelProperty param is provided when creating new, empty
        // VROKeyFrameAnimations to be used for storing animation data.
        for (int i = 0; i < elementCount; i ++) {
            std::unique_ptr<VROKeyframeAnimationFrame> frame
                    = std::unique_ptr<VROKeyframeAnimationFrame>(new VROKeyframeAnimationFrame());
            framesOut.push_back(std::move(frame));
        }
    } else if (VROStringUtil::strcmpinsensitive(channelProperty, "weights")) {
        // For CUBICSPLINE each keyframe has 3 × M scalars: [M in-tangents][M values][M out-tangents]
        size_t expectedCount = isCubicSpline
            ? framesOut.size() * numberOfMorphTargets * 3
            : framesOut.size() * numberOfMorphTargets;
        if (elementCount != expectedCount) {
            perr("Animation frame %s do not match number of morph keyframes %d, %d",
                 channelProperty.c_str(), (int) elementCount, (int) expectedCount);
            return false;
        }
    } else {
        // For CUBICSPLINE each keyframe has 3 elements: [in-tangent, value, out-tangent]
        size_t expectedCount = isCubicSpline ? framesOut.size() * 3 : framesOut.size();
        if (elementCount != expectedCount) {
            perr("Animation frame %s do not match number of keyframes %d, %d",
                 channelProperty.c_str(), (int) elementCount, (int) framesOut.size());
            return false;
        }
    }

    // Channel type flags for CUBICSPLINE tangent handling
    bool isTranslationCh = VROStringUtil::strcmpinsensitive(channelProperty, "translation");
    bool isScaleCh       = VROStringUtil::strcmpinsensitive(channelProperty, "scale");
    bool isRotationCh    = VROStringUtil::strcmpinsensitive(channelProperty, "rotation");
    bool isWeightsCh     = VROStringUtil::strcmpinsensitive(channelProperty, "weights");

    // Tangent storage for CUBICSPLINE Hermite baking (translation/scale share vec3 tangents;
    // rotation uses quaternion tangents). Sized to the current keyframe count.
    std::vector<VROVector3f>   inTangentsVec3(framesOut.size());
    std::vector<VROVector3f>  outTangentsVec3(framesOut.size());
    std::vector<VROQuaternion>  inTangentsQuat(framesOut.size());
    std::vector<VROQuaternion> outTangentsQuat(framesOut.size());
    bool hasTangents = false;

    // Now process that buffer to produce the right output data.
    const tinygltf::Buffer &gBuffer = gModel.buffers[gIndiceBufferView.buffer];
    std::vector<float> tempVec;
    int morphIndex = 0;
    VROByteBuffer buffer((char *)gBuffer.data.data() + dataOffset, dataLength, false);
    for (int elementIndex = 0; elementIndex < (int)elementCount; elementIndex++) {

        // Set the buffer position to begin at each element index - Ex: Each Vec4.
        buffer.setPosition(elementIndex * bufferViewStride);
        tempVec.clear();

        // For the current element, cycle through each of its float or type component
        // and convert them into a float through the math conversions required by gLTF.
        for (int componentCount = 0; componentCount < getTypeSize(gType); componentCount ++) {
            if (gTypeComponent == GLTFTypeComponent::Float) {
                float floatData = buffer.readFloat();
                tempVec.push_back(floatData);
            } else if (gTypeComponent == GLTFTypeComponent::UnsignedShort) {
                unsigned short uShortData = buffer.readUnsignedShort();
                float point = uShortData / 65535.0;
                tempVec.push_back(point);
            } else if (gTypeComponent == GLTFTypeComponent::Short) {
                short shortData = buffer.readShort();
                float point = std::max(shortData / 32767.0, -1.0);
                tempVec.push_back(point);
            } else if (gTypeComponent == GLTFTypeComponent::UnsignedByte) {
                unsigned uByteData = buffer.readUnsignedByte();
                float point = uByteData / 255.0;
                tempVec.push_back(point);
            } else if (gTypeComponent == GLTFTypeComponent::Byte) {
                signed char byteData = buffer.readByte();
                float point = std::max(byteData / 127.0, -1.0);
                tempVec.push_back(point);
            } else {
                pwarn("Invalid element type in Animation Accessor Data: %d", gTypeComponent);
                return false;
            }
        }

        // For CUBICSPLINE output channels, each keyframe has three consecutive elements:
        //   [in-tangent, value, out-tangent] for translation/scale/rotation
        //   or per keyframe: [M in-tangents][M values][M out-tangents] for weights.
        // Compute the true frame index and triplet position (0=in, 1=value, 2=out).
        int frameIndex = elementIndex;
        int tripletPos = 1;  // default: value element (LINEAR / STEP)
        int weightMorphIdx = morphIndex;
        if (isCubicSpline && !VROStringUtil::strcmpinsensitive(channelProperty, kVROGLTFInputSamplerKey)) {
            if (isWeightsCh) {
                int totalPerFrame = numberOfMorphTargets * 3;
                int posInFrame    = elementIndex % totalPerFrame;
                frameIndex        = elementIndex / totalPerFrame;
                tripletPos        = posInFrame / numberOfMorphTargets;  // 0=in, 1=val, 2=out
                weightMorphIdx    = posInFrame % numberOfMorphTargets;
            } else {
                tripletPos  = elementIndex % 3;   // 0=in, 1=value, 2=out
                frameIndex  = elementIndex / 3;
            }
        } else if (isWeightsCh && numberOfMorphTargets > 0) {
            // LINEAR/STEP weights: data is packed [frame0_m0, frame0_m1, ..., frame1_m0, ...]
            // elementIndex spans N_frames * N_targets, so divide to get the true frame index.
            frameIndex     = elementIndex / numberOfMorphTargets;
            weightMorphIdx = morphIndex;  // already tracked by the morphIndex counter below
        }

        if (isTranslationCh && tempVec.size() == 3) {
            if (tripletPos == 1) {
                framesOut[frameIndex]->translation = {tempVec[0], tempVec[1], tempVec[2]};
            } else if (isCubicSpline) {
                VROVector3f tangent(tempVec[0], tempVec[1], tempVec[2]);
                if (tripletPos == 0) inTangentsVec3[frameIndex]  = tangent;
                else                 outTangentsVec3[frameIndex] = tangent;
                hasTangents = true;
            }
        } else if (isRotationCh && tempVec.size() == 4) {
            if (tripletPos == 1) {
                framesOut[frameIndex]->rotation = {tempVec[0], tempVec[1], tempVec[2], tempVec[3]};
            } else if (isCubicSpline) {
                VROQuaternion tangent(tempVec[0], tempVec[1], tempVec[2], tempVec[3]);
                if (tripletPos == 0) inTangentsQuat[frameIndex]  = tangent;
                else                 outTangentsQuat[frameIndex] = tangent;
                hasTangents = true;
            }
        } else if (isScaleCh && tempVec.size() == 3) {
            if (tripletPos == 1) {
                framesOut[frameIndex]->scale = {tempVec[0], tempVec[1], tempVec[2]};
            } else if (isCubicSpline) {
                VROVector3f tangent(tempVec[0], tempVec[1], tempVec[2]);
                if (tripletPos == 0) inTangentsVec3[frameIndex]  = tangent;
                else                 outTangentsVec3[frameIndex] = tangent;
                hasTangents = true;
            }
        } else if (VROStringUtil::strcmpinsensitive(channelProperty, kVROGLTFInputSamplerKey)) {
            framesOut[elementIndex]->time = tempVec[0];
        } else if (isWeightsCh) {
            // For CUBICSPLINE weights, only write the value elements (tripletPos == 1).
            // Tangent baking for morph weights is not yet implemented.
            if (tripletPos == 1) {
                int meshIndex = gModel.nodes[channelTarget].mesh;
                std::string key = getMorphTargetName(gModel,
                                                     gModel.meshes[meshIndex],
                                                     gModel.meshes[meshIndex].primitives.front(),
                                                     weightMorphIdx);
                framesOut[frameIndex]->morphWeights[key] = tempVec[0];
            }
            // For LINEAR/STEP, advance morphIndex as before.
            if (!isCubicSpline) {
                morphIndex++;
                if (morphIndex >= numberOfMorphTargets) {
                    morphIndex = 0;
                }
            }
        } else {
            pwarn("Invalid target path %s with data size %d provided for gLTF.", channelProperty.c_str(), (int) tempVec.size());
            return false;
        }
    }

    // Hermite resampling for CUBICSPLINE translation / scale / rotation channels.
    // Pre-bakes the cubic spline into dense linear keyframes so the existing linear
    // animation system produces smooth curves without modification.
    if (isCubicSpline && hasTangents && (int)framesOut.size() >= 2) {
        const int SUBSTEPS = 8;  // sub-steps per original keyframe segment
        std::vector<std::unique_ptr<VROKeyframeAnimationFrame>> resampled;
        resampled.reserve((framesOut.size() - 1) * SUBSTEPS + 1);

        for (int k = 0; k < (int)framesOut.size() - 1; k++) {
            float tau0   = framesOut[k]->time;
            float tau1   = framesOut[k + 1]->time;
            float dtNorm = tau1 - tau0;
            // glTF tangents are in value/second; convert to value/normalized-time.
            float tangentScale = dtNorm * animDuration;

            for (int j = 0; j < SUBSTEPS; j++) {
                float c  = (float)j / SUBSTEPS;
                float c2 = c * c, c3 = c2 * c;
                float h00 =  2*c3 - 3*c2 + 1;
                float h10 =    c3 - 2*c2 + c;
                float h01 = -2*c3 + 3*c2;
                float h11 =    c3 - c2;

                auto f = std::unique_ptr<VROKeyframeAnimationFrame>(new VROKeyframeAnimationFrame());
                f->time        = tau0 + dtNorm * c;
                f->morphWeights = framesOut[k]->morphWeights;

                if (isTranslationCh) {
                    const VROVector3f &p0 = framesOut[k]->translation;
                    const VROVector3f &p1 = framesOut[k + 1]->translation;
                    const VROVector3f m0  = outTangentsVec3[k]     * tangentScale;
                    const VROVector3f m1  = inTangentsVec3[k + 1]  * tangentScale;
                    f->translation = VROVector3f(h00*p0.x + h10*m0.x + h01*p1.x + h11*m1.x,
                                                 h00*p0.y + h10*m0.y + h01*p1.y + h11*m1.y,
                                                 h00*p0.z + h10*m0.z + h01*p1.z + h11*m1.z);
                }
                if (isScaleCh) {
                    const VROVector3f &p0 = framesOut[k]->scale;
                    const VROVector3f &p1 = framesOut[k + 1]->scale;
                    const VROVector3f m0  = outTangentsVec3[k]     * tangentScale;
                    const VROVector3f m1  = inTangentsVec3[k + 1]  * tangentScale;
                    f->scale = VROVector3f(h00*p0.x + h10*m0.x + h01*p1.x + h11*m1.x,
                                           h00*p0.y + h10*m0.y + h01*p1.y + h11*m1.y,
                                           h00*p0.z + h10*m0.z + h01*p1.z + h11*m1.z);
                }
                if (isRotationCh) {
                    const VROQuaternion &p0 = framesOut[k]->rotation;
                    const VROQuaternion &p1 = framesOut[k + 1]->rotation;
                    float m0X = outTangentsQuat[k].X     * tangentScale;
                    float m0Y = outTangentsQuat[k].Y     * tangentScale;
                    float m0Z = outTangentsQuat[k].Z     * tangentScale;
                    float m0W = outTangentsQuat[k].W     * tangentScale;
                    float m1X = inTangentsQuat[k + 1].X  * tangentScale;
                    float m1Y = inTangentsQuat[k + 1].Y  * tangentScale;
                    float m1Z = inTangentsQuat[k + 1].Z  * tangentScale;
                    float m1W = inTangentsQuat[k + 1].W  * tangentScale;
                    f->rotation = VROQuaternion(
                        h00*p0.X + h10*m0X + h01*p1.X + h11*m1X,
                        h00*p0.Y + h10*m0Y + h01*p1.Y + h11*m1Y,
                        h00*p0.Z + h10*m0Z + h01*p1.Z + h11*m1Z,
                        h00*p0.W + h10*m0W + h01*p1.W + h11*m1W);
                    f->rotation.normalize();
                }
                resampled.push_back(std::move(f));
            }
        }

        // Append the final original keyframe.
        auto last = std::unique_ptr<VROKeyframeAnimationFrame>(new VROKeyframeAnimationFrame());
        last->time        = framesOut.back()->time;
        last->translation = framesOut.back()->translation;
        last->scale       = framesOut.back()->scale;
        last->rotation    = framesOut.back()->rotation;
        last->morphWeights = framesOut.back()->morphWeights;
        resampled.push_back(std::move(last));

        framesOut = std::move(resampled);
    }

    return true;
}

bool VROGLTFLoader::processSkeletalAnimation(const tinygltf::Model &model,
                                     std::map<int, std::vector<std::pair<int, std::vector<int>>>> &skeletalAnimToSkinToNodeMap) {
    if (skeletalAnimToSkinToNodeMap.size() == 0) {
        return true;
    }

    // Build a per-skin map (the original single-skin type) and resample each skin's channels
    // onto a common time-grid independently, then process each (animation, skin) pair.
    for (auto &animEntry : skeletalAnimToSkinToNodeMap) {
        int skeletalAnimationIndex = animEntry.first;

        // Iterate every skin driven by this animation.
        for (auto &skinPair : animEntry.second) {
            int skinIndex = skinPair.first;
            std::vector<int> &intersectingJoints = skinPair.second;

            // Build a single-skin map for this (animation, skin) pair and resample its channels
            // onto a shared grid so every joint's track is index-aligned.
            std::map<int, std::pair<int, std::vector<int>>> singleSkinMap;
            singleSkinMap[skeletalAnimationIndex] = std::make_pair(skinIndex, intersectingJoints);
            resampleSkeletalChannelsToCommonGrid(singleSkinMap, skinIndex);

            int rootJointIndexForSkin = _skinIndexToSkeletonRootJoint[skinIndex];
            int animatedNodeIndexFirst = _skinIndexToJointNodeIndex[skinIndex][rootJointIndexForSkin];

            // Grab keyframe channels for the root joint (or any joint if root has none).
            std::vector<std::shared_ptr<VROKeyframeAnimation>> animatedChannels;
            animatedChannels = _nodeKeyFrameAnims[animatedNodeIndexFirst][skeletalAnimationIndex];
            if (animatedChannels.size() == 0) {
                for (auto jointNodeIdx : intersectingJoints) {
                    animatedChannels = _nodeKeyFrameAnims[jointNodeIdx][skeletalAnimationIndex];
                    if (animatedChannels.size() != 0) {
                        break;
                    }
                }
            }

            if (animatedChannels.size() == 0) {
                pwarn("Viro: No animations found for skin %d in animation %d", skinIndex, skeletalAnimationIndex);
                continue;
            }

            // Pick the channel with the most keyframes as the authoritative time base.
            int channelIndex = 0;
            if (animatedChannels.size() > 1) {
                size_t maxFrames = 0;
                for (int ci = 0; ci < (int)animatedChannels.size(); ci++) {
                    size_t n = animatedChannels[ci]->getFrames().size();
                    if (n > maxFrames) { maxFrames = n; channelIndex = ci; }
                }
            }

            std::shared_ptr<VROKeyframeAnimation> keyFrameAnim = animatedChannels[channelIndex];
            float totalDuration = keyFrameAnim->getDuration();
            std::vector<std::unique_ptr<VROSkeletalAnimationFrame>> skeletalFrames;
            const std::vector<std::unique_ptr<VROKeyframeAnimationFrame>> &frames = keyFrameAnim->getFrames();
            for (int i = 0; i < (int)frames.size(); i++) {
                std::unique_ptr<VROSkeletalAnimationFrame> skeletalFrame =
                    std::unique_ptr<VROSkeletalAnimationFrame>(new VROSkeletalAnimationFrame());
                skeletalFrame->time = frames[i]->time;
                // Legacy mode: boneTransforms store (glTF_IBM * worldAnimatedJoint), and VROSkinner
                // applies inv(IBM) * transform * IBM = worldAnimated * IBM — correct glTF skinning.
                skeletalFrame->boneTransformsLegacy = true;
                skeletalFrames.push_back(std::move(skeletalFrame));
            }

            std::shared_ptr<VROSkinner> currentSkinner = _skinMap[skinIndex];
            for (int i = 0; i < (int)frames.size(); i++) {
                std::map<int, VROMatrix4f> computedAnimatedJointTrans;
                if (!processSkeletalTransformsForFrame(model, skinIndex, skeletalAnimationIndex,
                                                       channelIndex, i, rootJointIndexForSkin, computedAnimatedJointTrans)) {
                    return false;
                }
                // Iterate by actual joint keys (not 0..size-1) to correctly handle skeletons
                // whose root joint is not at index 0.
                for (auto &entry : computedAnimatedJointTrans) {
                    int jointI = entry.first;
                    VROMatrix4f invBind = _skinMap[skinIndex]->getSkeleton()->getBone(jointI)->getBindTransform();
                    VROMatrix4f computedAnimatedBoneTrans = invBind.multiply(entry.second);
                    skeletalFrames[i]->boneIndices.push_back(jointI);
                    skeletalFrames[i]->boneTransforms.push_back(computedAnimatedBoneTrans);
                }
            }

            std::shared_ptr<VROSkeletalAnimation> skeletalAnimation =
                std::make_shared<VROSkeletalAnimation>(currentSkinner, skeletalFrames, totalDuration);
            skeletalAnimation->setName(keyFrameAnim->getName());
            _skinSkeletalAnims[skinIndex].push_back(skeletalAnimation);

            // Do NOT clear joint-node keyframe animations here. Keeping them on the VRONodes
            // allows rigid-body meshes that are children of joint nodes to inherit the correct
            // world transform during skeletal animation (their parent joint VRONode gets its
            // TRS updated, propagating the transform down the scene graph hierarchy).
            // Skinned meshes are unaffected — their vertex positions come entirely from the
            // bone UBO in the shader, not from node world-transform inheritance.
        }
    }
    return true;
}

/*
 Resample every animation channel of a skin onto a single common time-grid, then merge each
 joint's per-property (translation/rotation/scale/morph) channels into one VROKeyframeAnimation.

 glTF lets the channels within one animation use samplers with different keyframe counts and time
 grids — a very common Blender/Mixamo export pattern: bones that don't move are exported as a
 2-keyframe STEP channel while moving bones get a dense LINEAR channel. The downstream skeletal
 pipeline (processSkeletalTransformsForFrame) samples every joint by a shared integer frame index,
 so it requires every joint's track to have the same frame count and aligned indices.

 The previous implementation (VIRO-5741) satisfied that by *dropping* every channel whose grid did
 not match the first joint's — which silently discarded the motion of every moving bone whenever
 the first joint happened to be a constant 2-keyframe channel (e.g. a static "Root"), leaving the
 model frozen. Instead we now build the union of all channel key times and resample each channel
 onto it (slerp for rotation, lerp for translation/scale/morph, hold-left for STEP samplers,
 clamped at each channel's ends). This is lossless for piecewise-linear and step data, and leaves
 single-grid models unchanged. Note: this fixes single-clip playback; true multi-clip layering
 (blending separate named clips with per-bone weights) is a separate effort that additionally
 requires localBoneTransforms on the GLB path.
 */
void VROGLTFLoader::resampleSkeletalChannelsToCommonGrid(std::map<int, std::pair<int, std::vector<int>>> &skeletalAnimToNodeSkinPair,
                                                         int skinIndex) {
    const float kTimeEpsilon = 1e-5f;
    const size_t kMaxGridFrames = 2000;

    for (auto &animToSkinToNodePair : skeletalAnimToNodeSkinPair) {
        int skeletalAnimationIndex = animToSkinToNodePair.first;
        std::vector<int> &nodeIndices = animToSkinToNodePair.second.second;

        // 1. Determine the clip duration and the union of absolute key times across every channel
        //    of every joint in this skin.
        float clipDuration = 0;
        size_t maxChannelFrames = 0;
        std::vector<float> unionTimes;
        for (int nodeIndex : nodeIndices) {
            auto nodeIt = _nodeKeyFrameAnims.find(nodeIndex);
            if (nodeIt == _nodeKeyFrameAnims.end()) {
                continue;
            }
            auto animIt = nodeIt->second.find(skeletalAnimationIndex);
            if (animIt == nodeIt->second.end()) {
                continue;
            }
            for (const std::shared_ptr<VROKeyframeAnimation> &chan : animIt->second) {
                float chanDur = chan->getDuration();
                // Defense-in-depth: skip a channel whose duration is non-finite or
                // negative (a degenerate rig) so a bad value can never reach the
                // std::sort() below — a NaN there violates strict-weak-ordering and
                // corrupts the heap (crash).
                if (isnan(chanDur) || isinf(chanDur) || chanDur < 0.0f) {
                    continue;
                }
                clipDuration = std::max(clipDuration, chanDur);
                const auto &frames = chan->getFrames();
                maxChannelFrames = std::max(maxChannelFrames, frames.size());
                for (const auto &f : frames) {
                    // Channel frame times are normalized to [0, 1] by the channel's own duration
                    // (see convertChannelToKeyFrameAnimation); recover absolute seconds so grids
                    // from channels of differing duration are comparable.
                    float t = f->time * chanDur;
                    if (!isnan(t) && !isinf(t)) {
                        unionTimes.push_back(t);
                    }
                }
            }
        }
        if (clipDuration <= 0 || unionTimes.empty()) {
            continue;
        }

        // Sort + epsilon-dedup the union, guaranteeing the [0, clipDuration] endpoints.
        unionTimes.push_back(0.0f);
        unionTimes.push_back(clipDuration);
        std::sort(unionTimes.begin(), unionTimes.end());
        std::vector<float> gridTimes;
        gridTimes.reserve(unionTimes.size());
        for (float t : unionTimes) {
            t = std::min(std::max(t, 0.0f), clipDuration);
            if (gridTimes.empty() || (t - gridTimes.back()) > kTimeEpsilon) {
                gridTimes.push_back(t);
            }
        }

        // Density cap: bound per-frame skinning cost for pathological assets. Never silent.
        if (gridTimes.size() > kMaxGridFrames) {
            size_t n = std::min(kMaxGridFrames, std::max((size_t)2, maxChannelFrames));
            pinfo("Viro: GLTF skeletal anim %d skin %d has %zu union keyframes; resampling to a uniform %zu-frame grid (density cap).",
                  skeletalAnimationIndex, skinIndex, gridTimes.size(), n);
            gridTimes.clear();
            for (size_t i = 0; i < n; i++) {
                gridTimes.push_back(clipDuration * (float)i / (float)(n - 1));
            }
        }

        // 2. Resample + merge each joint's channels onto the shared grid. The merged frames are
        //    normalized by the shared clip duration so every joint's resulting track is index-aligned.
        for (int nodeIndex : nodeIndices) {
            auto nodeIt = _nodeKeyFrameAnims.find(nodeIndex);
            if (nodeIt == _nodeKeyFrameAnims.end()) {
                continue;
            }
            auto animIt = nodeIt->second.find(skeletalAnimationIndex);
            if (animIt == nodeIt->second.end() || animIt->second.empty()) {
                continue;
            }
            std::vector<std::shared_ptr<VROKeyframeAnimation>> &channels = animIt->second;

            std::vector<std::unique_ptr<VROKeyframeAnimationFrame>> mergedFrames;
            mergedFrames.reserve(gridTimes.size());
            for (float t : gridTimes) {
                auto mf = std::unique_ptr<VROKeyframeAnimationFrame>(new VROKeyframeAnimationFrame());
                mf->time = t / clipDuration;
                mergedFrames.push_back(std::move(mf));
            }

            bool hasTrans = false, hasRotation = false, hasScale = false, hasMorph = false;
            std::string animName;
            for (const std::shared_ptr<VROKeyframeAnimation> &chan : channels) {
                const auto &frames = chan->getFrames();
                if (frames.empty()) {
                    continue;
                }
                if (chan->getName().length() > 0) {
                    animName = chan->getName();
                }
                float chanDur = chan->getDuration();
                bool step = (chan->getTimingFunctionType() == VROTimingFunctionType::Step);

                // Absolute key times for this channel, for bracket search against the grid.
                std::vector<float> keyAbs(frames.size());
                for (size_t k = 0; k < frames.size(); k++) {
                    keyAbs[k] = frames[k]->time * chanDur;
                }

                for (size_t gi = 0; gi < gridTimes.size(); gi++) {
                    float tAbs = gridTimes[gi];
                    size_t kA, kB;
                    float alpha;
                    if (tAbs <= keyAbs.front()) {
                        kA = kB = 0;                  alpha = 0.0f;   // clamp to first key
                    } else if (tAbs >= keyAbs.back()) {
                        kA = kB = frames.size() - 1;  alpha = 0.0f;   // clamp to last key
                    } else {
                        size_t hi = (size_t)(std::upper_bound(keyAbs.begin(), keyAbs.end(), tAbs) - keyAbs.begin());
                        kB = hi;
                        kA = hi - 1;
                        float span = keyAbs[kB] - keyAbs[kA];
                        alpha = (span > kTimeEpsilon) ? (tAbs - keyAbs[kA]) / span : 0.0f;
                    }
                    const VROKeyframeAnimationFrame *fA = frames[kA].get();
                    const VROKeyframeAnimationFrame *fB = frames[kB].get();

                    // STEP samplers hold the left key; LINEAR (and pre-baked CUBICSPLINE) interpolate.
                    // Every property the channel has is copied, not only the first: a raw glTF
                    // channel carries one, but a joint shared by several skins comes back here
                    // already merged by an earlier skin's pass, with all of them.
                    if (chan->_hasTranslation) {
                        hasTrans = true;
                        mergedFrames[gi]->translation = step ? fA->translation
                                                             : fA->translation.interpolate(fB->translation, alpha);
                    }
                    if (chan->_hasScale) {
                        hasScale = true;
                        mergedFrames[gi]->scale = step ? fA->scale
                                                       : fA->scale.interpolate(fB->scale, alpha);
                    }
                    if (chan->_hasRotation) {
                        hasRotation = true;
                        mergedFrames[gi]->rotation = step ? fA->rotation
                                                          : VROQuaternion::slerp(fA->rotation, fB->rotation, alpha);
                    }
                    if (chan->_hasMorphWeights) {
                        hasMorph = true;
                        std::map<std::string, float> weights;
                        for (const auto &kv : fA->morphWeights) {
                            float a = kv.second;
                            auto bIt = fB->morphWeights.find(kv.first);
                            float b = (bIt != fB->morphWeights.end()) ? bIt->second : a;
                            weights[kv.first] = step ? a : (a + (b - a) * alpha);
                        }
                        mergedFrames[gi]->morphWeights = weights;
                    }
                }
            }

            std::shared_ptr<VROKeyframeAnimation> merged
                = std::make_shared<VROKeyframeAnimation>(mergedFrames,
                                                         clipDuration,
                                                         hasTrans,
                                                         hasRotation,
                                                         hasScale,
                                                         hasMorph);
            merged->setName(animName);
            channels.clear();
            channels.push_back(merged);
        }
    }
}

// Helper: read a glTF node's rest-pose TRS directly from its fields (no matrix decomposition).
// For nodes that specify a full matrix instead of TRS, we decompose it — but animated joints
// in glTF always use separate TRS fields, so this path is rarely hit.
static void getNodeRestTRS(const tinygltf::Model &gModel, int nodeIndex,
                           VROVector3f &outT, VROVector3f &outS, VROQuaternion &outR) {
    const tinygltf::Node &n = gModel.nodes[nodeIndex];
    outT = n.translation.size() >= 3
        ? VROVector3f((float)n.translation[0], (float)n.translation[1], (float)n.translation[2])
        : VROVector3f();
    outS = n.scale.size() >= 3
        ? VROVector3f((float)n.scale[0], (float)n.scale[1], (float)n.scale[2])
        : VROVector3f(1, 1, 1);
    outR = n.rotation.size() >= 4
        ? VROQuaternion((float)n.rotation[0], (float)n.rotation[1], (float)n.rotation[2], (float)n.rotation[3])
        : VROQuaternion();
    if (n.matrix.size() == 16) {
        std::vector<float> fm(n.matrix.begin(), n.matrix.end());
        VROMatrix4f mat(&fm[0]);
        outS = mat.extractScale();
        outR = mat.extractRotation(outS);
        outT = mat.extractTranslation();
    }
}

bool VROGLTFLoader::processSkeletalTransformsForFrame(const tinygltf::Model &gModel,
                                                      int skin,
                                                      int animationIndex,
                                                      int subAnimPropertyIndex,
                                                      int keyFrameTime,
                                                      int currentJointIndex,
                                                      std::map<int, VROMatrix4f> &transformsOut) {
    // Each joint's world transform is the product of the local transforms of every node
    // from the top of its chain down to the joint, as glTF defines it: animated at this
    // frame where the animation drives the node, at rest otherwise. Nodes between two
    // joints count, and so do a joint's ancestors outside the skin, but the skinned mesh's
    // own ancestors do not: the renderer applies them as the mesh's model matrix.
    // (subAnimPropertyIndex and currentJointIndex are kept for the signature: every node
    // the animation drives was merged onto one grid, so frame keyFrameTime is the same
    // instant for all of them.)
    (void) subAnimPropertyIndex;
    (void) currentJointIndex;

    std::map<int, VROMatrix4f> worldOfNode;
    std::function<VROMatrix4f(int)> world = [&](int node) -> VROMatrix4f {
        auto cached = worldOfNode.find(node);
        if (cached != worldOfNode.end()) {
            return cached->second;
        }

        VROVector3f t; VROVector3f sc; VROQuaternion r;
        getNodeRestTRS(gModel, node, t, sc, r);
        auto nodeAnims = _nodeKeyFrameAnims.find(node);
        if (nodeAnims != _nodeKeyFrameAnims.end()) {
            auto anims = nodeAnims->second.find(animationIndex);
            if (anims != nodeAnims->second.end()) {
                for (const std::shared_ptr<VROKeyframeAnimation> &anim : anims->second) {
                    // Clamp per channel: a channel shorter than the timebase holds its
                    // last key instead of dropping back to the rest pose.
                    const auto &frames = anim->getFrames();
                    if (frames.empty()) {
                        continue;
                    }
                    const int idx = keyFrameTime < (int) frames.size() ? keyFrameTime : (int) frames.size() - 1;
                    const VROKeyframeAnimationFrame &frame = *frames[idx];
                    if (anim->_hasTranslation) t = frame.translation;
                    if (anim->_hasRotation)    r = frame.rotation;
                    if (anim->_hasScale)       sc = frame.scale;
                }
            }
        }
        VROMatrix4f local;
        local.toIdentity();
        local.scale(sc.x, sc.y, sc.z);
        local = r.getMatrix() * local;
        local.translate(t);

        VROMatrix4f result = local;
        auto parent = _nodeParentMap.find(node);
        if (parent != _nodeParentMap.end() &&
            !(_skinMeshAncestors.count(skin) && _skinMeshAncestors[skin].count(parent->second))) {
            result = world(parent->second).multiply(local);
        }
        worldOfNode[node] = result;
        return result;
    };

    for (auto &joint : _skinIndexToJointNodeIndex[skin]) {
        transformsOut[joint.first] = world(joint.second);
    }
    return true;
}

void VROGLTFLoader::injectGLTF(std::shared_ptr<VRONode> gltfNode,
                             std::shared_ptr<VRONode> rootNode,
                             std::shared_ptr<VRODriver> driver,
                             std::function<void(std::shared_ptr<VRONode> node, bool success)> onFinish) {
    if (gltfNode) {
        // The top-level glTF Node is a dummy; all of the data is stored in the children, so we
        // simply transfer those children over to the destination node. Each is captured as
        // it loaded first: that is the rest pose a reset returns the model to.
        for (std::shared_ptr<VRONode> child : gltfNode->getChildNodes()) {
            child->captureRestPose(true);
            rootNode->addChildNode(child);
        }

        // Recompute the node's umbrellaBoundingBox and set the atomic rendering properties before
        // we notify the user that their glTF has finished loading
        rootNode->recomputeUmbrellaBoundingBox();
        rootNode->syncAppThreadProperties();
        rootNode->setIgnoreEventHandling(rootNode->getIgnoreEventHandling());
        rootNode->setHoldRendering(true);

        // Don't hold a strong reference to the Node: hydrateAsync stores its callback (and
        // thus all copied lambda variables, including the Node) in VROTexture, which can
        // expose us to strong reference cycles (Node <--> Texture). While the callback is
        // cleaned up after hydration completes, it's possible that hydrate will never
        // complete if the Node is quickly removed.
        std::weak_ptr<VRONode> node_w = rootNode;
        VROModelIOUtil::hydrateAsync(rootNode, [node_w, onFinish] {
            std::shared_ptr<VRONode> node_s = node_w.lock();
            if (node_s) {
                if (onFinish) {
                    onFinish(node_s, true);
                }
                node_s->setHoldRendering(false);
            }
        }, driver);
    }
    else {
        if (onFinish) {
            onFinish(rootNode, false);
        }
    }
}

bool VROGLTFLoader::processScene(const tinygltf::Model &gModel, std::shared_ptr<VRONode> rootNode, const tinygltf::Scene &gScene,
                                 std::shared_ptr<VRODriver> driver) {
    std::shared_ptr<VRONode> sceneNode = std::make_shared<VRONode>();
    sceneNode->setName(gScene.name);

    std::vector<int> gNodeIndexes = gScene.nodes;
    for (int gNodeIndex : gNodeIndexes) {
        collectMirroredNodes(gModel, gNodeIndex, false);
    }
    for (int gNodeIndex : gNodeIndexes) {
        // Fail fast if we have failed to process a node in the scene.
        if (!processNode(gModel, sceneNode, gNodeIndex, driver)) {
            return false;
        }
    }

    rootNode->addChildNode(sceneNode);
    return true;
}

bool VROGLTFLoader::processNode(const tinygltf::Model &gModel, std::shared_ptr<VRONode> &parentNode, int gNodeIndex,
                                std::shared_ptr<VRODriver> driver) {
    tinygltf::Node gNode = gModel.nodes[gNodeIndex];

    // Grab the main transformations for this node.
    std::vector<double> gScale = gNode.scale;
    std::vector<double> gPos = gNode.translation;
    std::vector<double> gRot = gNode.rotation;
    VROVector3f pos = gPos.size() > 0 ? VROVector3f(gPos[0], gPos[1], gPos[2]) : VROVector3f();
    VROVector3f scale = gScale.size() > 0 ? VROVector3f(gScale[0], gScale[1], gScale[2]) : VROVector3f(1,1,1);
    VROQuaternion rot = gRot.size() > 0 ? VROQuaternion(gRot[0], gRot[1], gRot[2], gRot[3]) : VROQuaternion();

    // If a transformation matrix is provided, we use that instead.
    std::vector<double> gMat = gNode.matrix;
    if (gMat.size() > 0) {
        std::vector<float> gFloatMatrix;
        for (int i = 0; i < 16; i ++) {
            gFloatMatrix.push_back((float)gMat[i]);
        }
        VROMatrix4f mat = VROMatrix4f(&gFloatMatrix[0]);
        pos = mat.extractTranslation();
        scale = mat.extractScale();
        rot = mat.extractRotation(scale);
    }

    // Finally set the parsed transforms on VRONode.
    std::shared_ptr<VRONode> node = std::make_shared<VRONode>();
    node->setPosition(pos);
    node->setScale(scale);
    node->setRotation(rot);
    node->setName(gNode.name);
    sNodesByIndex[gNodeIndex] = node;

    // KHR_node_visibility: a node with visible false is hidden with all its descendants.
    auto visibility = gNode.extensions.find("KHR_node_visibility");
    if (visibility != gNode.extensions.end() && visibility->second.IsObject() &&
        visibility->second.Has("visible") && visibility->second.Get("visible").IsBool() &&
        !visibility->second.Get("visible").Get<bool>()) {
        node->setHidden(true);
    }

    // Record the VRONode and its bind-pose TRS for nodes that have keyframe animations.
    // injectBindPoseAnimations() uses this after all nodes are processed to add single-frame
    // bind-pose reset animations for animation names a node doesn't participate in —
    // preventing joints from retaining stale transforms when animations are switched.
    if (_nodeKeyFrameAnims.find(gNodeIndex) != _nodeKeyFrameAnims.end()) {
        _nodeGLTFMap[gNodeIndex] = node;
        _nodeBindPos[gNodeIndex]   = pos;
        _nodeBindScale[gNodeIndex] = scale;
        _nodeBindRot[gNodeIndex]   = rot;
    }

    // Process the Geometry for this node, if any.
    // Fail fast if we have failed to process the node's mesh.
    int meshIndex = gNode.mesh;
    sBuildingMirroredMesh = gNode.skin < 0 && sMirroredNodes.count(gNodeIndex) > 0;
    bool meshBuilt = meshIndex < 0 || processMesh(gModel, node, gModel.meshes[meshIndex], meshIndex, driver);
    sBuildingMirroredMesh = false;
    if (!meshBuilt) {
        return false;
    }

    // Process the Camera for this node, if any (glTF 2.0 camera support).
    int cameraIndex = gNode.camera;
    if (cameraIndex >= 0 && !processCamera(gModel, node, cameraIndex)) {
        return false;
    }

    // Process the Light for this node, if any (KHR_lights_punctual extension).
    int lightIndex = gNode.light;
    if (lightIndex >= 0 && !processLight(gModel, node, lightIndex)) {
        return false;
    }

    // After processing the nodes of this model, process skins if any.
    std::shared_ptr<VROGeometry> geom = node->getGeometry();
    if (geom != nullptr && gNode.skin >= 0) {
        int skinIndex = gNode.skin;

        // Retrieve bone attribute sources that were cached by processMesh for this mesh.
        // These are the JOINTS_0 and WEIGHTS_0 data that map each vertex to its influencing
        // bones — required for GPU skeletal deformation. Rebuild the VROSkinner with them so
        // the vertex shader receives correct bone index / weight data.
        std::shared_ptr<VROGeometrySource> boneIndices;
        std::shared_ptr<VROGeometrySource> boneWeights;
        auto idxIt = _meshBoneIndices.find(meshIndex);
        auto wgtIt = _meshBoneWeights.find(meshIndex);
        if (idxIt != _meshBoneIndices.end()) boneIndices = idxIt->second;
        if (wgtIt != _meshBoneWeights.end()) boneWeights = wgtIt->second;

        if (!boneIndices || !boneWeights) {
            pwarn("Skinner for mesh %d / skin %d is missing bone index or weight data — "
                  "skeletal deformation will not work.", meshIndex, skinIndex);
        }

        std::shared_ptr<VROSkeleton> skeleton  = _skinMap[skinIndex]->getSkeleton();
        // Use getBindTransforms() (= the IBM values from the GLTF file) as boneSpaceTransforms
        // so the new VROSkinner stores _bindTransforms = IBM and _inverseBindTransforms = IBM.invert().
        // getInverseBindTransforms() would return IBM.invert(), producing an inverted skinner and
        // corrupted skeletal deformation (IBM applied twice, wrong direction).
        const std::vector<VROMatrix4f> &bindTransforms = _skinMap[skinIndex]->getBindTransforms();
        std::shared_ptr<VROSkinner> skinner = std::make_shared<VROSkinner>(
            skeleton, VROMatrix4f(), bindTransforms, boneIndices, boneWeights);
        _skinMap[skinIndex] = skinner;

        skinner->setSkinnerNode(node);
        geom->setSkinner(skinner);
        for (const std::shared_ptr<VROMaterial> &material : geom->getMaterials()) {
#if VRO_METAL
            material->addShaderModifier(VROBoneUBOMetal::createSkinningShaderModifier(false));
#else
            material->addShaderModifier(VROBoneUBO::createSkinningShaderModifier(false));
#endif
        }

        // The bone UBO already encodes world-space vertex positions including all ancestor
        // transforms (via nonSkinAncestors in processSkeletalTransformsForFrame). The vertex
        // shader multiplies by model_matrix on top of the skinned result, which would
        // double-apply any non-identity node transform (e.g. Hand.R/Hand.L scale=100).
        // Reset the skinned mesh node to identity so model_matrix = I in the shader.
        node->setPosition({0, 0, 0});
        node->setScale({1, 1, 1});
        node->setRotation(VROQuaternion());
    }

    // Set the animations on this node, if any.
    if (_nodeKeyFrameAnims.find(gNodeIndex) != _nodeKeyFrameAnims.end()) {
        for (int i = 0; i < _nodeKeyFrameAnims[gNodeIndex].size(); i ++) {
            // Add in parallel all animated keyframe properties within this
            // animation, within this node.
            for (auto anim : _nodeKeyFrameAnims[gNodeIndex][i]) {
                node->addAnimation(anim->getName(), anim);
            }
        }
    }

    if (_skinSkeletalAnims.find(gNode.skin) != _skinSkeletalAnims.end()) {
        for (std::shared_ptr<VROSkeletalAnimation> anim : _skinSkeletalAnims[gNode.skin]){
            node->addAnimation(anim->getName(), anim);
        }
    }

    parentNode->addChildNode(node);

    // Recursively process each child node, if any.
    std::vector<int> gNodeChildrenIndexes = gNode.children;
    for (int gNodeIndex : gNodeChildrenIndexes) {
        // Fail fast if we have failed to process a node in the scene.
        if (!processNode(gModel, node, gNodeIndex, driver)) {
            return false;
        }
    }
    return true;
}

bool VROGLTFLoader::processCamera(const tinygltf::Model &gModel, std::shared_ptr<VRONode> &node, int cameraIndex) {
    if (cameraIndex < 0 || cameraIndex >= gModel.cameras.size()) {
        pwarn("Invalid camera index: %d", cameraIndex);
        return false;
    }

    const tinygltf::Camera &gCamera = gModel.cameras[cameraIndex];
    std::shared_ptr<VRONodeCamera> camera = std::make_shared<VRONodeCamera>();

    if (gCamera.type == "perspective") {
        camera->setProjectionType(VROCameraProjectionType::Perspective);

        const tinygltf::PerspectiveCamera &persp = gCamera.perspective;

        // glTF yfov is in radians, VRONodeCamera expects degrees
        float fovDegrees = persp.yfov * (180.0f / M_PI);
        camera->setFieldOfViewY(fovDegrees);

        camera->setNearClippingPlane(persp.znear);

        // zfar of 0 means infinite projection (optional in glTF spec)
        if (persp.zfar > 0) {
            camera->setFarClippingPlane(persp.zfar);
        } else {
            // Use a large default for infinite projection
            camera->setFarClippingPlane(10000.0f);
        }

        // aspectRatio is optional; 0 means use viewport aspect
        if (persp.aspectRatio > 0) {
            camera->setAspectRatio(persp.aspectRatio);
        }

        pinfo("Loaded perspective camera '%s': fov=%.1f°, near=%.3f, far=%.1f",
              gCamera.name.c_str(), fovDegrees, persp.znear, persp.zfar);

    } else if (gCamera.type == "orthographic") {
        camera->setProjectionType(VROCameraProjectionType::Orthographic);

        const tinygltf::OrthographicCamera &ortho = gCamera.orthographic;

        camera->setOrthographicWidth(ortho.xmag);
        camera->setOrthographicHeight(ortho.ymag);
        camera->setNearClippingPlane(ortho.znear);
        camera->setFarClippingPlane(ortho.zfar);

        pinfo("Loaded orthographic camera '%s': xmag=%.2f, ymag=%.2f, near=%.3f, far=%.1f",
              gCamera.name.c_str(), ortho.xmag, ortho.ymag, ortho.znear, ortho.zfar);

    } else {
        pwarn("Unknown camera type: %s", gCamera.type.c_str());
        return false;
    }

    node->setCamera(camera);
    return true;
}

bool VROGLTFLoader::processLight(const tinygltf::Model &gModel, std::shared_ptr<VRONode> &node, int lightIndex) {
    if (lightIndex < 0 || lightIndex >= gModel.lights.size()) {
        pwarn("Invalid light index: %d", lightIndex);
        return false;
    }

    const tinygltf::Light &gLight = gModel.lights[lightIndex];

    // Map glTF light type to VROLightType
    VROLightType lightType;
    if (gLight.type == "directional") {
        lightType = VROLightType::Directional;
    } else if (gLight.type == "point") {
        lightType = VROLightType::Omni;
    } else if (gLight.type == "spot") {
        lightType = VROLightType::Spot;
    } else {
        pwarn("Unknown light type: %s", gLight.type.c_str());
        return false;
    }

    std::shared_ptr<VROLight> light = std::make_shared<VROLight>(lightType);

    // Set light name
    if (!gLight.name.empty()) {
        light->setName(gLight.name);
    }

    // Set light color (glTF uses linear RGB)
    if (gLight.color.size() >= 3) {
        light->setColor({(float)gLight.color[0], (float)gLight.color[1], (float)gLight.color[2]});
    }

    // Set light intensity
    // glTF uses candela for point/spot lights, lux for directional lights
    // ViroCore intensity is typically 0-1000, so we map accordingly
    // For now, pass through the intensity directly as ViroCore can handle various ranges
    light->setIntensity((float)gLight.intensity * 1000.0f);

    // Set attenuation based on range for point and spot lights
    if (lightType == VROLightType::Omni || lightType == VROLightType::Spot) {
        if (gLight.range > 0) {
            // Use range as the end distance for attenuation
            light->setAttenuationStartDistance(0.0f);
            light->setAttenuationEndDistance((float)gLight.range);
        }

        // For point/spot lights, the light position is the node position (handled by transform)
        // Direction for directional/spot lights is -Z in local space, handled by node rotation
    }

    // Set spot light cone angles
    if (lightType == VROLightType::Spot) {
        // glTF angles are in radians from the center axis, ViroCore uses full cone angles in degrees
        // glTF: innerConeAngle is half-angle, outerConeAngle is half-angle
        // ViroCore: spotInnerAngle/spotOuterAngle are full cone angles in degrees
        float innerAngleDegrees = (float)(gLight.innerConeAngle * 2.0 * 180.0 / M_PI);
        float outerAngleDegrees = (float)(gLight.outerConeAngle * 2.0 * 180.0 / M_PI);

        light->setSpotInnerAngle(innerAngleDegrees);
        light->setSpotOuterAngle(outerAngleDegrees);
    }

    // For directional and spot lights, set the default direction to -Z (glTF convention)
    if (lightType == VROLightType::Directional || lightType == VROLightType::Spot) {
        light->setDirection({0, 0, -1});
    }

    node->addLight(light);

    pinfo("Loaded %s light '%s': color=(%.2f,%.2f,%.2f), intensity=%.1f",
          gLight.type.c_str(), gLight.name.c_str(),
          gLight.color.size() >= 3 ? gLight.color[0] : 1.0,
          gLight.color.size() >= 3 ? gLight.color[1] : 1.0,
          gLight.color.size() >= 3 ? gLight.color[2] : 1.0,
          gLight.intensity);

    return true;
}

bool VROGLTFLoader::processSkinnerInverseBindData(const tinygltf::Model &gModel,
                                                  const tinygltf::Skin &skin,
                                                  std::vector<VROMatrix4f> &invBindTransformsOut) {
    // Process inverseBind Matrices from the gLTF Accessor
    const tinygltf::Accessor &gDataAcessor = gModel.accessors[skin.inverseBindMatrices];
    GLTFTypeComponent gTypeComponent;
    GLTFType gType;
    if (!getComponentType(gDataAcessor, gTypeComponent) || !getComponent(gDataAcessor, gType)) {
        perr("Invalid Animation channel data provided!");
        return false;
    }

    // Calculate the byte stride size if none is provided from the BufferView.
    const tinygltf::BufferView &gIndiceBufferView = gModel.bufferViews[gDataAcessor.bufferView];
    size_t bufferViewStride = gIndiceBufferView.byteStride;
    if (bufferViewStride == 0) {
        int sizeOfSingleElement = getTypeSize(gType) * getComponentTypeSize(gTypeComponent);
        bufferViewStride = sizeOfSingleElement;
    }

    // Determine offsets and data sizes representing the 'window of data' in the buffer
    size_t elementCount = gDataAcessor.count;
    size_t dataOffset = gDataAcessor.byteOffset + gIndiceBufferView.byteOffset;
    size_t dataLength = elementCount * bufferViewStride;

    // Now process that buffer to produce the right output data.
    const tinygltf::Buffer &gBuffer = gModel.buffers[gIndiceBufferView.buffer];
    std::vector<VROMatrix4f> invBindTransforms;
    VROByteBuffer buffer((char *)gBuffer.data.data() + dataOffset, dataLength, false);
    for (int elementIndex = 0; elementIndex < elementCount; elementIndex++) {

        // Set the buffer position to begin at each element index - Ex: Each Mat4.
        buffer.setPosition((elementIndex * bufferViewStride));

        // For the current element, cycle through each of its float or type component
        float invBindMatrix[16];
        for (int componentCount = 0; componentCount < 16; componentCount ++) {
            if (gTypeComponent == GLTFTypeComponent::Float) {
                float floatData = buffer.readFloat();
                invBindMatrix[componentCount] = floatData;
            } else {
                pwarn("Invalid element type in Animation Inverse Matrix Data: %d", gTypeComponent);
                return false;
            }
        }

        VROMatrix4f mat(invBindMatrix);
        invBindTransforms.push_back(mat);
    }
    invBindTransformsOut = invBindTransforms;
    return true;
}

bool VROGLTFLoader::processMesh(const tinygltf::Model &gModel, std::shared_ptr<VRONode> &rootNode, const tinygltf::Mesh &gMesh,
                                int meshIndex, std::shared_ptr<VRODriver> driver) {
    if (gMesh.primitives.size() <=0) {
        perr("GTLF requires mesh data to contain at least one primitive!");
        return false;
    }

    // Prepare our vec of elements (vertex indices) and sources (vertex attributes) to be parsed.
    std::vector<std::shared_ptr<VROGeometrySource>> sources;
    std::vector<std::shared_ptr<VROGeometryElement>> elements;
    std::vector<std::shared_ptr<VROMaterial>> materials;
    std::map<int, std::shared_ptr<VROMorpher>> morphers;

    // A single mesh may contain more than one type of primitive type to be drawn. Cycle through them here.
    const std::vector<tinygltf::Primitive> &gPrimitives = gMesh.primitives;
    for (tinygltf::Primitive gPrimitive : gPrimitives) {
        // The material's texture transform and the UV set its textures sample
        // (KHR_texture_transform, texCoord).
        GLTFTextureTransform textureTransform = materialTextureTransform(gModel, gPrimitive.material);

        // Grab vertex indexing information needed for creating meshes.
        bool successVertex = processVertexElement(gModel, gPrimitive, elements);
        // A glTF occlusion map on its own UV set (a lightmap) samples that set as Texcoord1.
        int occlusionSet = occlusionOwnTexcoordSet(gModel, gPrimitive.material, textureTransform.texCoord);
        if (occlusionSet >= 0 &&
            gPrimitive.attributes.find("TEXCOORD_" + VROStringUtil::toString(occlusionSet)) == gPrimitive.attributes.end()) {
            occlusionSet = -1;
        }
        bool successAttributes = processVertexAttributes(gModel, gPrimitive.attributes, sources, elements.size() - 1, driver,
                                                         textureTransform.texCoord, occlusionSet);
        if (successVertex && sBuildingMirroredMesh) {
            reverseTriangleWinding(elements.back());
        }
        processTangent(elements, sources, elements.size() - 1);
        
        if (!successVertex || !successAttributes) {
            pwarn("Failed to process mesh %s.", gMesh.name.c_str());
            return false;
        }

        // Grab the material pertaining to this primitive in this mesh.
        int gMatIndex = gPrimitive.material;
        std::shared_ptr<VROMaterial> material = nullptr;
        if (gMatIndex >= 0) {
            const tinygltf::Material &gMat = gModel.materials[gMatIndex];
            material = getMaterial(gModel, gMat);
            if (textureTransform.present || sAnimatedTransformMaterials.count(gMatIndex)) {
                material->getDiffuse().setContentsTransform(textureTransformMatrix(textureTransform));
            }
            if (occlusionSet >= 0) {
                material->getAmbientOcclusion().setTexcoordSet(1);
            }
            sMaterialsByIndex[gMatIndex].push_back(material);
        }

        // Process Morph targets for each primitive.
        if (!processMorphTargets(gModel, gMesh, gPrimitive, material, sources, elements, morphers, driver)) {
            pwarn("Failed to process morph target for mesh %s.", gMesh.name.c_str());
            return false;
        }

        if (material != nullptr) {
            materials.push_back(material);
        }
    }

    // Apply a default material if none has been specified.
    if (materials.size() == 0) {
        materials.push_back(std::make_shared<VROMaterial>());
    }

    // Cache JOINTS_0 / WEIGHTS_0 sources so processNode can wire them into VROSkinner.
    for (const std::shared_ptr<VROGeometrySource> &src : sources) {
        if (src->getSemantic() == VROGeometrySourceSemantic::BoneIndices) {
            _meshBoneIndices[meshIndex] = src;
        } else if (src->getSemantic() == VROGeometrySourceSemantic::BoneWeights) {
            _meshBoneWeights[meshIndex] = src;
        }
    }

    // Finally construct our geometry with the processed vertex and attribute data.
    std::shared_ptr<VROGeometry> geometry = std::make_shared<VROGeometry>(sources, elements);
    
    geometry->setName(gMesh.name);
    rootNode->setGeometry(geometry);
    geometry->setMaterials(materials);
    geometry->setMorphers(morphers);
    return true;
}

void VROGLTFLoader::processTangent(std::vector<std::shared_ptr<VROGeometryElement>> &elements,
                                   std::vector<std::shared_ptr<VROGeometrySource>> &sources,
                                   size_t geoElementIndex) {
    // Determine if tangent data is missing and thus needs to be calculated.
    std::shared_ptr<VROGeometrySource> pos = nullptr;
    std::shared_ptr<VROGeometrySource> texcoord = nullptr;
    std::shared_ptr<VROGeometrySource> normal = nullptr;
    std::shared_ptr<VROGeometrySource> tangent = nullptr;

    for (auto &source : sources) {
        if (source->getGeometryElementIndex() != geoElementIndex) {
            continue;
        }

        VROGeometrySourceSemantic semantic = source->getSemantic();
        if (semantic == VROGeometrySourceSemantic::Vertex) {
            pos = source;
        } else if (semantic == VROGeometrySourceSemantic::Normal) {
            normal = source;
        } else if (semantic == VROGeometrySourceSemantic::Texcoord) {
            texcoord = source;
        } else if (semantic == VROGeometrySourceSemantic::Tangent) {
            tangent = source;
        }
    }

    // Return if we already have tangent data.
    if (tangent != nullptr) {
        return;
    }

    // Else, to calculate tangent, we MUST have positional, texcoord and normal data.
    if (normal == nullptr || pos == nullptr || texcoord == nullptr) {
        pwarn("Unable to generate missing tangents for this model");
        return;
    }

    std::vector<VROVector3f> posArray;
    pos->processVertices([&posArray](int index, VROVector4f vertex) {
        posArray.push_back(VROVector3f(vertex.x, vertex.y, vertex.z));
    });

    std::vector<VROVector3f> normArray;
    normal->processVertices([&normArray](int index, VROVector4f vertex) {
        normArray.push_back(VROVector3f(vertex.x, vertex.y, vertex.z));
    });

    std::vector<VROVector3f> texCoordArray;
    texcoord->processVertices([&texCoordArray](int index, VROVector4f vertex) {
        texCoordArray.push_back(VROVector3f(vertex.x, vertex.y, vertex.z));
    });

    std::vector<int> elementIndicesArray;
    std::shared_ptr<VROGeometryElement> targetedElement = elements[geoElementIndex];
    targetedElement->processIndices([&elementIndicesArray](int index, int indexRead) {
        elementIndicesArray.push_back(indexRead);
    });

    // Generate the tangents for this model given the attributes for this element index.
    std::vector<VROVector4f> generatedTangents;
    regenerateTangent(posArray, normArray, texCoordArray, elementIndicesArray, generatedTangents);
    if (generatedTangents.size() <= 0) {
        pwarn("Unable to generate tangents for this model");
        return;
    }

    // Finally store the data back into a Tangent geometry source.
    int sizeOfTangent = 4;
    int vertexSize = pos->getVertexCount();
    float *dataOut = new float[vertexSize * sizeOfTangent];
    for (int i = 0; i < vertexSize; i ++ ) {
        dataOut[(i * sizeOfTangent)]     = generatedTangents[i].x;
        dataOut[(i * sizeOfTangent) + 1] = generatedTangents[i].y;
        dataOut[(i * sizeOfTangent) + 2] = generatedTangents[i].z;
        dataOut[(i * sizeOfTangent) + 3] = generatedTangents[i].w;        
    }

    int sizeOfSingleTangent = getTypeSize(GLTFType::Vec4) * getComponentTypeSize(GLTFTypeComponent::Float);
    std::shared_ptr<VROData> indexData = std::make_shared<VROData>((void *) dataOut,
                                        vertexSize * sizeOfSingleTangent,
                                        VRODataOwnership::Move);
    tangent = std::make_shared<VROGeometrySource>(indexData,
                                        VROGeometrySourceSemantic::Tangent,
                                        vertexSize,
                                        true,
                                        getTypeSize(GLTFType::Vec4),
                                        getComponentTypeSize(GLTFTypeComponent::Float),
                                        0,
                                        sizeOfSingleTangent);
    tangent->setGeometryElementIndex((int) geoElementIndex);
    sources.push_back(tangent);
    return;
}

void VROGLTFLoader::regenerateTangent(std::vector<VROVector3f> &posArray,
                                      std::vector<VROVector3f> &normArray,
                                      std::vector<VROVector3f> &texCoordArray,
                                      std::vector<int> &elementIndicesArray,
                                      std::vector<VROVector4f> &generatedTangents) {
    int vertexSize = (int) posArray.size();
    // Sanity check.
    if (normArray.size() != vertexSize
        || texCoordArray.size() != vertexSize) {
        pwarn("Unable to missing generate tangents for this model - vertex count does not match.");
        return;
    }

    VROVector3f *tan1 = new VROVector3f[vertexSize * 2];
    VROVector3f *tan2 = tan1 + vertexSize;

    // For each triangle, compute the tangent and bitangent
    for (size_t i = 0; i < elementIndicesArray.size(); i += 3) {
        int i1 = elementIndicesArray[i + 0];
        int i2 = elementIndicesArray[i + 1];
        int i3 = elementIndicesArray[i + 2];

        VROVector3f &var1 = posArray[i1];
        VROVector3f &var2 = posArray[i2];
        VROVector3f &var3 = posArray[i3];

        VROVector3f v1(var1.x, var1.y, var1.z);
        VROVector3f v2(var2.x, var2.y, var2.z);
        VROVector3f v3(var3.x, var3.y, var3.z);

        VROVector3f &texcoord1 = texCoordArray[i1];
        VROVector3f &texcoord2 = texCoordArray[i2];
        VROVector3f &texcoord3 = texCoordArray[i3];

        VROVector3f w1(texcoord1.x, texcoord1.y, 0);
        VROVector3f w2(texcoord2.x, texcoord2.y, 0);
        VROVector3f w3(texcoord3.x, texcoord3.y, 0);

        float x1 = v2.x - v1.x;
        float x2 = v3.x - v1.x;
        float y1 = v2.y - v1.y;
        float y2 = v3.y - v1.y;
        float z1 = v2.z - v1.z;
        float z2 = v3.z - v1.z;

        float s1 = w2.x - w1.x;
        float s2 = w3.x - w1.x;
        float t1 = w2.y - w1.y;
        float t2 = w3.y - w1.y;

        float r = 1.0f / (s1 * t2 - s2 * t1);
        VROVector3f sdir((t2 * x1 - t1 * x2) * r, (t2 * y1 - t1 * y2) * r, (t2 * z1 - t1 * z2) * r);
        VROVector3f tdir((s1 * x2 - s2 * x1) * r, (s1 * y2 - s2 * y1) * r, (s1 * z2 - s2 * z1) * r);

        // ADD the tangent to the existing value; this way we average across all triangles
        // that share this vertex. Note we do not normalize, and that is intentional: we
        // want larger triangles to have a bigger "impact" than smaller triangles
        tan1[i1] += sdir;
        tan1[i2] += sdir;
        tan1[i3] += sdir;

        tan2[i1] += tdir;
        tan2[i2] += tdir;
        tan2[i3] += tdir;
    }

    VROVector3f *tan3 = tan1 + vertexSize;
    for (size_t i = 0; i < vertexSize; i++) {
        VROVector3f n = { normArray[i].x, normArray[i].y, normArray[i].z };
        VROVector3f t = tan1[i];

        // Gram-Schmidt orthogonalize
        VROVector3f tangent = (t - n * n.dot(t)).normalize();

        // Calculate handedness
        float handedness = (n.cross(t).dot(tan3[i]) < 0.0F) ? -1.0F : 1.0F;

        // Ensure that tangent is valid before saving it.
        float magnitude = tangent.magnitude();
        if (!isnan(magnitude) && !isinf(magnitude)) {
            generatedTangents.push_back({tangent.x, tangent.y, tangent.z, handedness});
            continue;
        }

        // Else, generate a default tangent with perpendicular assumptions.
        VROVector3f c1 = n.cross(VROVector3f(0,0,1));
        VROVector3f c2 = n.cross(VROVector3f(0,1,0));
        VROVector3f tangent2;
        if (c1.magnitude() > c2.magnitude()) {
            tangent2 = c1;
        } else {
            tangent2 = c2;
        }

        tangent = tangent.normalize();
        generatedTangents.push_back({tangent2.x, tangent2.y, tangent2.z, -1.0});
    }

    delete[] tan1;
}

bool VROGLTFLoader::processVertexElement(const tinygltf::Model &gModel,
                                         const tinygltf::Primitive &gPrimitive,
                                         std::vector<std::shared_ptr<VROGeometryElement>> &elements) {
    // Grab primitive type to be drawn for this geometry.
    VROGeometryPrimitiveType primitiveType;
    if (!getPrimitiveType(gPrimitive.mode, primitiveType)) {
        return false;
    }

    // Grab the vertex indices for this primitive.
    int gPrimitiveIndicesIndex = gPrimitive.indices;
    if (gPrimitiveIndicesIndex < 0) {
        // No indices provided - generate sequential indices for glDrawArrays equivalent
        // Get vertex count from POSITION attribute
        auto posIt = gPrimitive.attributes.find("POSITION");
        if (posIt == gPrimitive.attributes.end()) {
            perr("Non-indexed primitive requires POSITION attribute to determine vertex count");
            return false;
        }

        const tinygltf::Accessor &posAccessor = gModel.accessors[posIt->second];
        size_t vertexCount = posAccessor.count;

        if (vertexCount == 0) {
            perr("Non-indexed primitive has zero vertices");
            return false;
        }

        // Determine how many indices we need based on primitive type
        size_t indexCount = vertexCount;

        // Handle TRIANGLE_FAN conversion for non-indexed case
        if (gPrimitive.mode == TINYGLTF_MODE_TRIANGLE_FAN) {
            if (vertexCount < 3) {
                perr("TRIANGLE_FAN requires at least 3 vertices");
                return false;
            }
            size_t numTriangles = vertexCount - 2;
            indexCount = numTriangles * 3;
        }

        // Handle LINE_LOOP conversion for non-indexed case
        if (gPrimitive.mode == TINYGLTF_MODE_LINE_LOOP) {
            indexCount = vertexCount + 1; // Add one to close the loop
        }

        // Use unsigned int for indices to support large meshes
        int bytesPerIndex = sizeof(uint32_t);
        size_t dataLength = indexCount * bytesPerIndex;
        uint32_t *indices = new uint32_t[indexCount];

        if (gPrimitive.mode == TINYGLTF_MODE_TRIANGLE_FAN) {
            // Generate triangle indices from fan: (0,1,2), (0,2,3), (0,3,4), ...
            size_t numTriangles = vertexCount - 2;
            for (size_t i = 0; i < numTriangles; i++) {
                indices[i * 3 + 0] = 0;
                indices[i * 3 + 1] = (uint32_t)(i + 1);
                indices[i * 3 + 2] = (uint32_t)(i + 2);
            }
        } else if (gPrimitive.mode == TINYGLTF_MODE_LINE_LOOP) {
            // Generate line indices and close the loop
            for (size_t i = 0; i < vertexCount; i++) {
                indices[i] = (uint32_t)i;
            }
            indices[vertexCount] = 0; // Close the loop
        } else {
            // Generate sequential indices: 0, 1, 2, 3, ...
            for (size_t i = 0; i < vertexCount; i++) {
                indices[i] = (uint32_t)i;
            }
        }

        int primitiveCount = VROGeometryUtilGetPrimitiveCount((int)indexCount, primitiveType);
        std::shared_ptr<VROData> data = std::make_shared<VROData>((void *)indices,
                                                                  (int)dataLength,
                                                                  VRODataOwnership::Move);
        std::shared_ptr<VROGeometryElement> element
                = std::make_shared<VROGeometryElement>(data,
                                                       primitiveType,
                                                       primitiveCount,
                                                       bytesPerIndex,
                                                       false); // unsigned int is not signed
        elements.push_back(element);
        return true;
    }

    // Grab the accessor that maps to a bufferView through which to view the data buffer
    // representing this geometry's indexed vertices.
    const tinygltf::Accessor &gIndicesAccessor = gModel.accessors[gPrimitiveIndicesIndex];
    GLTFTypeComponent gTypeComponent;
    GLTFType gType;
    if (!getComponentType(gIndicesAccessor, gTypeComponent) || !getComponent(gIndicesAccessor, gType)) {
        return false;
    }

    // Warn here if the indexed vertex data is NOT of the proper type expected by GLTF for vertex indexing.
    if (gType != GLTFType::Scalar
        && gTypeComponent != GLTFTypeComponent::UnsignedByte
        && gTypeComponent != GLTFTypeComponent::UnsignedInt
        && gTypeComponent != GLTFTypeComponent::UnsignedShort
        && gTypeComponent != GLTFTypeComponent::Short) {
        perror("Unsupported primitive type provided for GLTF vertex indexes");
        return false;
    }

    // Calculate the byte stride size if none is provided from the BufferView.
    const tinygltf::BufferView &gIndiceBufferView = gModel.bufferViews[gIndicesAccessor.bufferView];
    size_t bufferViewStride = gIndiceBufferView.byteStride;
    if (bufferViewStride == 0) {
        int sizeOfSingleElement = getTypeSize(gType) * getComponentTypeSize(gTypeComponent);
        bufferViewStride = sizeOfSingleElement;
    }

    // Determine offsets and data sizes representing the indexed vertices's 'window of data' in the buffer
    size_t elementCount = gIndicesAccessor.count;
    size_t dataOffset = gIndicesAccessor.byteOffset + gIndiceBufferView.byteOffset;
    size_t dataLength = elementCount * bufferViewStride;

    // Get the raw buffer data
    const tinygltf::Buffer &gBuffer = gModel.buffers[gIndiceBufferView.buffer];
    const unsigned char *srcData = gBuffer.data.data() + dataOffset;
    int bytesPerIndex = getComponentTypeSize(gTypeComponent);

    // 8-bit indices (legal glTF) are widened to 16 bits: the GL substrate draws a
    // 1-byte index buffer as GL_UNSIGNED_INT, reading past its end, and Metal has
    // no 8-bit index type at all.
    std::vector<uint16_t> widenedIndices;
    if (gTypeComponent == GLTFTypeComponent::UnsignedByte) {
        widenedIndices.resize(elementCount);
        for (size_t i = 0; i < elementCount; i++) {
            widenedIndices[i] = srcData[i * bufferViewStride];
        }
        srcData = (const unsigned char *) widenedIndices.data();
        gTypeComponent = GLTFTypeComponent::UnsignedShort;
        bytesPerIndex = 2;
        bufferViewStride = 2;
        dataLength = elementCount * 2;
    }

    // Handle LINE_LOOP: Convert to Line by appending the first index at the end
    if (gPrimitive.mode == TINYGLTF_MODE_LINE_LOOP) {
        size_t newElementCount = elementCount + 1;
        size_t newDataLength = newElementCount * bytesPerIndex;
        unsigned char *convertedData = new unsigned char[newDataLength];

        // Copy original indices
        memcpy(convertedData, srcData, dataLength);
        // Append first index at end to close the loop
        memcpy(convertedData + dataLength, srcData, bytesPerIndex);

        int primitiveCount = (int)(newElementCount / 2);
        std::shared_ptr<VROData> data = std::make_shared<VROData>((void *)convertedData,
                                                                  newDataLength,
                                                                  VRODataOwnership::Move);
        std::shared_ptr<VROGeometryElement> element
                = std::make_shared<VROGeometryElement>(data,
                                                       primitiveType,
                                                       primitiveCount,
                                                       bytesPerIndex,
                                                       gTypeComponent != GLTFTypeComponent::UnsignedByte &&
                                                       gTypeComponent != GLTFTypeComponent::UnsignedShort);
        elements.push_back(element);
        return true;
    }

    // Handle TRIANGLE_FAN: Convert to Triangles
    // Fan with n vertices generates (n-2) triangles: (0,1,2), (0,2,3), (0,3,4), ...
    if (gPrimitive.mode == TINYGLTF_MODE_TRIANGLE_FAN) {
        if (elementCount < 3) {
            perr("TRIANGLE_FAN requires at least 3 vertices");
            return false;
        }

        size_t numTriangles = elementCount - 2;
        size_t newElementCount = numTriangles * 3;
        size_t newDataLength = newElementCount * bytesPerIndex;
        unsigned char *convertedData = new unsigned char[newDataLength];

        // Read original indices into a temporary buffer for easier manipulation
        VROByteBuffer srcBuffer((char *)srcData, dataLength, false);
        std::vector<uint32_t> originalIndices;
        for (size_t i = 0; i < elementCount; i++) {
            srcBuffer.setPosition(i * bytesPerIndex);
            uint32_t index;
            if (bytesPerIndex == 1) {
                index = srcBuffer.readUnsignedByte();
            } else if (bytesPerIndex == 2) {
                index = srcBuffer.readUnsignedShort();
            } else {
                index = srcBuffer.readUnsignedInt();
            }
            originalIndices.push_back(index);
        }

        // Generate triangle indices from the fan
        VROByteBuffer dstBuffer((char *)convertedData, newDataLength, false);
        for (size_t i = 0; i < numTriangles; i++) {
            uint32_t i0 = originalIndices[0];
            uint32_t i1 = originalIndices[i + 1];
            uint32_t i2 = originalIndices[i + 2];

            if (bytesPerIndex == 1) {
                dstBuffer.writeUnsignedByte((unsigned char)i0);
                dstBuffer.writeUnsignedByte((unsigned char)i1);
                dstBuffer.writeUnsignedByte((unsigned char)i2);
            } else if (bytesPerIndex == 2) {
                dstBuffer.writeUnsignedShort((unsigned short)i0);
                dstBuffer.writeUnsignedShort((unsigned short)i1);
                dstBuffer.writeUnsignedShort((unsigned short)i2);
            } else {
                dstBuffer.writeUnsignedInt(i0);
                dstBuffer.writeUnsignedInt(i1);
                dstBuffer.writeUnsignedInt(i2);
            }
        }

        int primitiveCount = (int)numTriangles;
        std::shared_ptr<VROData> data = std::make_shared<VROData>((void *)convertedData,
                                                                  newDataLength,
                                                                  VRODataOwnership::Move);
        std::shared_ptr<VROGeometryElement> element
                = std::make_shared<VROGeometryElement>(data,
                                                       primitiveType,
                                                       primitiveCount,
                                                       bytesPerIndex,
                                                       gTypeComponent != GLTFTypeComponent::UnsignedByte &&
                                                       gTypeComponent != GLTFTypeComponent::UnsignedShort);
        elements.push_back(element);
        return true;
    }

    // Standard case: directly use the buffer data
    int primitiveCount = VROGeometryUtilGetPrimitiveCount((int) gIndicesAccessor.count, primitiveType);
    std::shared_ptr<VROData> data = widenedIndices.empty()
        ? std::make_shared<VROData>((void *)gBuffer.data.data(), dataLength, dataOffset)
        : std::make_shared<VROData>((void *)widenedIndices.data(), dataLength, VRODataOwnership::Copy);
    std::shared_ptr<VROGeometryElement> element
            = std::make_shared<VROGeometryElement>(data,
                                                   primitiveType,
                                                   primitiveCount,
                                                   bytesPerIndex,
                                                   gTypeComponent != GLTFTypeComponent::UnsignedByte &&
                                                   gTypeComponent != GLTFTypeComponent::UnsignedShort);
    elements.push_back(element);
    return true;
}

bool VROGLTFLoader::processVertexAttributes(const tinygltf::Model &gModel,
                                            std::map<std::string, int> &gAttributes,
                                            std::vector<std::shared_ptr<VROGeometrySource>> &sources,
                                            size_t geoElementIndex,
                                            std::shared_ptr<VRODriver> driver,
                                            int texcoordSet,
                                            int texcoord1Set) {
    if (gAttributes.size() <= 0) {
        return false;
    }

    // The UV set the material's textures sample. When it is not TEXCOORD_0 and the
    // primitive has it, that set is the texture coordinates, in place of TEXCOORD_0.
    std::string texcoordName = "TEXCOORD_" + VROStringUtil::toString(texcoordSet);
    bool otherTexcoordSet = texcoordSet > 0 && gAttributes.find(texcoordName) != gAttributes.end();
    // A second set, sampled by a texture with its own UV set (the occlusion map).
    std::string texcoord1Name = texcoord1Set >= 0 ? "TEXCOORD_" + VROStringUtil::toString(texcoord1Set) : "";

    // Iterate through each Vertex Attribute (Position / Normals / etc) to parse its data
    for (auto const& gAttribute : gAttributes) {
        std::string attributeName = gAttribute.first;
        int attributeAccessorIndex = gAttribute.second;

        // Ensure we only parse valid attributes, gracefully skip over the ones we do not yet support
        VROGeometrySourceSemantic attributeType = getGeometryAttribute(attributeName);
        if (otherTexcoordSet && attributeName == "TEXCOORD_0") {
            attributeType = VROGeometrySourceSemantic::Invalid;
        }
        if (otherTexcoordSet && attributeName == texcoordName) {
            attributeType = VROGeometrySourceSemantic::Texcoord;
        }
        if (!texcoord1Name.empty() && attributeName == texcoord1Name) {
            if (attributeName == texcoordName && attributeType == VROGeometrySourceSemantic::Texcoord) {
                // Both sets are this one: it is read once, as the texcoord source.
            } else {
                attributeType = VROGeometrySourceSemantic::Texcoord1;
            }
        }
        if (attributeType == VROGeometrySourceSemantic::Invalid) {
            continue;
        }

        // Grab the accessor that maps to a bufferView through which to access the data buffer
        // representing this attribute's raw data.
        const tinygltf::Accessor &gAttributeAccesor = gModel.accessors[attributeAccessorIndex];
        GLTFType gType;
        GLTFTypeComponent gTypeComponent;
        if (!getComponentType(gAttributeAccesor, gTypeComponent) || !getComponent(gAttributeAccesor, gType)) {
            return false;
        }

        std::shared_ptr<VROGeometrySource> source;

        // Sparse accessors (common on morph-target deltas — e.g. Blender only exports the
        // vertices that actually move) don't describe one contiguous memory window: they only
        // encode the elements that differ from a base, and per spec that base is OPTIONAL —
        // accessor.bufferView can legitimately be -1 when the accessor is sparse-only. Indexing
        // gModel.bufferViews[-1] in that case is an out-of-bounds vector read that hands back
        // garbage byteOffset/byteLength, which then sizes a vertex-buffer allocation — the
        // "std::length_error: vector" crash on GLB models with sparse morph targets. Materialize
        // those accessors into a dense, tightly-packed buffer instead of treating them as a window.
        if (gAttributeAccesor.sparse.isSparse || gAttributeAccesor.bufferView < 0) {
            std::vector<unsigned char> materializedData;
            if (!materializeAccessorData(gModel, gAttributeAccesor, gType, gTypeComponent, materializedData)) {
                pwarn("Failed to materialize sparse GLTF accessor data for attribute %s.", attributeName.c_str());
                return false;
            }

            // The accessor's own byteOffset has already been consumed while materializing —
            // present a zero-offset, tightly-packed accessor/bufferView pair downstream so it
            // isn't double-applied.
            tinygltf::Accessor denseAccessor = gAttributeAccesor;
            denseAccessor.byteOffset = 0;
            tinygltf::BufferView denseBufferView;
            denseBufferView.buffer = -1; // unused below: the materialized data is supplied directly, not via gModel.buffers
            denseBufferView.byteOffset = 0;
            denseBufferView.byteStride = 0;
            denseBufferView.byteLength = materializedData.size();

            if (attributeType != VROGeometrySourceSemantic::BoneWeights) {
                std::shared_ptr<VROVertexBuffer> vbo = driver->newVertexBuffer(
                    std::make_shared<VROData>((void *) materializedData.data(), (int) materializedData.size(),
                                              VRODataOwnership::Copy));
                source = buildGeometrySource(attributeType, gType, gTypeComponent, denseAccessor, denseBufferView, vbo);
            } else {
                tinygltf::Buffer denseBuffer;
                denseBuffer.data = materializedData;
                source = buildBoneWeightSource(gType, gTypeComponent, denseAccessor, denseBufferView, denseBuffer);
            }
        } else {
            // Determine the offsets and data sizes representing the 'window of data' for this attribute in the buffer
            const tinygltf::BufferView gIndiceBufferView = gModel.bufferViews[gAttributeAccesor.bufferView];

            if (attributeType != VROGeometrySourceSemantic::BoneWeights) {
                size_t bufferViewOffset = gIndiceBufferView.byteOffset;
                size_t bufferViewTotalSize = gIndiceBufferView.byteLength;

                // Process and cache the attribute data to be used by the VROGeometrySource associated with
                // this attribute. If we've already been processed (cached) it before, simply grab it.
                std::string key = VROStringUtil::toString(gAttributeAccesor.bufferView);
                std::shared_ptr<VROVertexBuffer> vbo;

                auto it = VROGLTFLoader::_dataCache.find(key);
                if (it == VROGLTFLoader::_dataCache.end()) {
                    const tinygltf::Buffer &gbuffer = gModel.buffers[gIndiceBufferView.buffer];
                    vbo = driver->newVertexBuffer(std::make_shared<VROData>((void *) gbuffer.data.data(), bufferViewTotalSize, bufferViewOffset));
                    VROGLTFLoader::_dataCache[key] = vbo;
                } else {
                    vbo = it->second;
                }
                source = buildGeometrySource(attributeType, gType, gTypeComponent, gAttributeAccesor, gIndiceBufferView, vbo);

            } else {
                const tinygltf::Buffer &gBuffer = gModel.buffers[gIndiceBufferView.buffer];
                source = buildBoneWeightSource(gType, gTypeComponent, gAttributeAccesor, gIndiceBufferView, gBuffer);
            }
        }

        // Because GLTF can have VROGeometryElements that corresponds to different sets of VROGeometrySources,
        // the render needs to be notified of this element-to-source mapping, so that the correct vertex
        // indices are bounded to and pointed by the right set of vertex attributes. Thus, we set the
        // correspondingly mapped VROGeometryElement index here to preserve that mapping.
        source->setGeometryElementIndex((int) geoElementIndex);
        sources.push_back(source);
    }

    return true;
}

bool VROGLTFLoader::processMorphTargets(const tinygltf::Model &gModel,
                                        const tinygltf::Mesh &gMesh,
                                        const tinygltf::Primitive &gPrimitive,
                                        std::shared_ptr<VROMaterial> &mat,
                                        std::vector<std::shared_ptr<VROGeometrySource>> &sources,
                                        std::vector<std::shared_ptr<VROGeometryElement>> &elements,
                                        std::map<int, std::shared_ptr<VROMorpher>> &morphers,
                                        std::shared_ptr<VRODriver> driver) {
    // Return early if we have no morph data to process for this geometry.
    if (gPrimitive.targets.size() <= 0) {
        return true;
    }

    // Error out if the mesh does not contain the material required for
    // implementing morph target shaders.
    if (mat == nullptr) {
        return false;
    }

    // Create a base set of geometry sources, required by VROMorpher.
    int elementIndex = (int) (elements.size() - 1);
    std::vector<std::shared_ptr<VROGeometrySource>> baseSources;
    for (std::shared_ptr<VROGeometrySource> &src : sources) {
        if (src->getGeometryElementIndex() == elementIndex) {
            baseSources.push_back(src);
        }
    }

    // Create our VROMorpher class with the base set of geometry sources.
    std::shared_ptr<VROMorpher> morpher = std::make_shared<VROMorpher>(baseSources, mat);

    // Next, grab the morph targets that we'll be applying onto our base geometry in VROMorpher.
    // We parse each raw gLTF morph target below, save it in our VROMorpher, and refer to it by
    // it's name / key.
    for (int targetIndex = 0; targetIndex < gPrimitive.targets.size(); targetIndex ++) {
        std::vector<std::shared_ptr<VROGeometrySource>> morphTargetSources;
        std::map<std::string, int> gAttributes = gPrimitive.targets[targetIndex];
        if (!processVertexAttributes(gModel, gAttributes, morphTargetSources, elements.size() -1, driver)) {
            pwarn("Invalid Attribute found for morph target!");
            return false;
        }

        // Quick sanity check to ensure we have the proper morphing data type.
        for (std::shared_ptr<VROGeometrySource> source : morphTargetSources) {
            if (source->getSemantic() != VROGeometrySourceSemantic::Vertex &&
                source->getSemantic() != VROGeometrySourceSemantic::Tangent &&
                source->getSemantic() != VROGeometrySourceSemantic::Normal) {
                pwarn("Unsupported Attribute found for morph target!");
                return false;
            }
        }

        // Grab the rest of the target's properties.
        std::string key = getMorphTargetName(gModel, gMesh, gPrimitive, targetIndex);
        float weight = 0.0;
        if (targetIndex < gMesh.weights.size()) {
            weight = gMesh.weights[targetIndex];
        }

        // Add the new target back to the VROMorpher.
        morpher->addTarget(morphTargetSources, key, weight);
    }

    morphers[elementIndex] = morpher;
    return true;
}

std::string VROGLTFLoader::getMorphTargetName(const tinygltf::Model &gModel,
                                              const tinygltf::Mesh &gMesh,
                                              const tinygltf::Primitive &gPrimitive,
                                              int targetIndex) {
    // Standard glTF convention (Blender, Three.js): morph target names live in
    // mesh.extras.targetNames as a JSON array.  Check this first before falling
    // back to accessor names, which are usually empty.
    const tinygltf::Value &extras = gMesh.extras;
    if (extras.IsObject() && extras.Has("targetNames")) {
        const tinygltf::Value &targetNames = extras.Get("targetNames");
        if (targetNames.IsArray() && targetIndex < (int)targetNames.ArrayLen()) {
            const tinygltf::Value &nameVal = targetNames.Get(targetIndex);
            if (nameVal.IsString()) {
                return nameVal.Get<std::string>();
            }
        }
    }

    // Fall back to accessor name (some exporters store the name there).
    std::string key = VROStringUtil::toString(targetIndex);
    std::map<std::string, int> gAttributes = gPrimitive.targets[targetIndex];
    if (gAttributes.size() > 0) {
        for (auto const& gAttribute : gAttributes) {
            int attributeAccessorIndex = gAttribute.second;
            const tinygltf::Accessor &gAttributeAccesor = gModel.accessors[attributeAccessorIndex];
            std::string name = gAttributeAccesor.name;

            // Break out as all accessors will have the same name.
            if (name.size() > 0) {
                key = name;
                break;
            }
        }
    }

    return key;
}

std::shared_ptr<VROGeometrySource> VROGLTFLoader::buildGeometrySource(VROGeometrySourceSemantic attributeType,
                                                                      GLTFType gType,
                                                                      GLTFTypeComponent gTypeComponent,
                                                                      const tinygltf::Accessor &gAttributeAccesor,
                                                                      const tinygltf::BufferView &gIndiceBufferView,
                                                                      std::shared_ptr<VROVertexBuffer> vbo) {
    bool isFloat = gTypeComponent == GLTFTypeComponent::Float;
    size_t attributeAccessorOffset = gAttributeAccesor.byteOffset;
    
    // Calculate the byte stride size if none is provided from the BufferView
    size_t bufferViewStride = gIndiceBufferView.byteStride;
    if (bufferViewStride == 0) {
        int sizeOfSingleElement = getTypeSize(gType) * getComponentTypeSize(gTypeComponent);
        bufferViewStride = sizeOfSingleElement;
    }
    
    // Build the GeometrySource
    int elementCount = (int) gAttributeAccesor.count;
    return std::make_shared<VROGeometrySource>(vbo,
                                               attributeType,
                                               elementCount,
                                               isFloat,
                                               getTypeSize(gType),
                                               getComponentTypeSize(gTypeComponent),
                                               attributeAccessorOffset,
                                               bufferViewStride);
}

std::shared_ptr<VROGeometrySource> VROGLTFLoader::buildBoneWeightSource(GLTFType gType,
                                                                        GLTFTypeComponent gTypeComponent,
                                                                        const tinygltf::Accessor &gAttributeAccesor,
                                                                        const tinygltf::BufferView &gIndiceBufferView,
                                                                        const tinygltf::Buffer &gbuffer) {
    size_t bufferViewOffset = gIndiceBufferView.byteOffset;
    size_t bufferViewTotalSize = gIndiceBufferView.byteLength;
    
    // Calculate the byte stride size if none is provided from the BufferView.
    size_t bufferViewStride = gIndiceBufferView.byteStride;
    if (bufferViewStride == 0) {
        int sizeOfSingleElement = getTypeSize(gType) * getComponentTypeSize(gTypeComponent);
        bufferViewStride = sizeOfSingleElement;
    }
    
    // gLTF requires the manual normalization of weighted bone attributes. As such,
    // we process them here before constructing our VROGeometrySource.
    VROByteBuffer buffer((char *) gbuffer.data.data() + bufferViewOffset, bufferViewTotalSize, false);
    
    // Parse the gLTF buffers for the weight of each bone and normalize them.
    // The normalized data is stored in dataOut: four floats a vertex, whatever the
    // component type in the file. Unused components (a VEC2 or VEC3 accessor) stay 0.
    const int kWeightsPerVertex = 4;
    int componentsInFile = std::min(getTypeSize(gType), kWeightsPerVertex);
    size_t dataOutLength = sizeof(float) * kWeightsPerVertex * gAttributeAccesor.count;
    // malloc, not new[]: VROData frees what it is moved with free().
    float *dataOut = (float *) calloc(kWeightsPerVertex * gAttributeAccesor.count, sizeof(float));
    for (int elementIndex = 0; elementIndex < gAttributeAccesor.count; elementIndex++) {

        // For the current element, cycle through each of its float or type component
        // and convert them into a float through the math conversions required by gLTF.
        buffer.setPosition(elementIndex * bufferViewStride + gAttributeAccesor.byteOffset);
        float weight[kWeightsPerVertex] = {0, 0, 0, 0};
        for (int componentCount = 0; componentCount < componentsInFile; componentCount++) {
            if (gTypeComponent == GLTFTypeComponent::Float) {
                weight[componentCount] = buffer.readFloat();
            } else if (gTypeComponent == GLTFTypeComponent::UnsignedByte) {
                weight[componentCount] = buffer.readUnsignedByte() / 255.0f;
            } else if (gTypeComponent == GLTFTypeComponent::UnsignedShort) {
                weight[componentCount] = buffer.readUnsignedShort() / 65535.0f;
            } else {
                perr("Invalid weighted bone data provided for the 3D glTF skinner.");
                free(dataOut);
                return {};
            }
        }

        // A vertex with no weights at all stays at zero: dividing would write NaNs.
        float totalWeight = weight[0] + weight[1] + weight[2] + weight[3];
        float scale = totalWeight > 0 ? 1.0f / totalWeight : 0.0f;
        for (int i = 0; i < kWeightsPerVertex; i++) {
            dataOut[(elementIndex * kWeightsPerVertex) + i] = weight[i] * scale;
        }
    }

    // Finally create our geometry source with the normalized data. It describes
    // dataOut, not the accessor: the weights are floats now, four bytes each, sixteen
    // a vertex. Describing them with the file's component type (one or two bytes,
    // not float) handed the renderer a quarter or half of the buffer, read as
    // integers, and a skinned mesh with byte or short weights flew apart.
    std::shared_ptr<VROData> indexData = std::make_shared<VROData>((void *) dataOut,
                                                                   (int) dataOutLength,
                                                                   VRODataOwnership::Move);
    return std::make_shared<VROGeometrySource>(indexData,
                                               VROGeometrySourceSemantic::BoneWeights,
                                               gAttributeAccesor.count,
                                               true,
                                               kWeightsPerVertex,
                                               (int) sizeof(float),
                                               0,
                                               (int) (sizeof(float) * kWeightsPerVertex));
}

std::shared_ptr<VROMaterial> VROGLTFLoader::getMaterial(const tinygltf::Model &gModel, const tinygltf::Material &gMat) {
    std::shared_ptr<VROMaterial> vroMat = std::make_shared<VROMaterial>();
    tinygltf::ParameterMap gAdditionalMap = gMat.additionalValues;

    // Process PBR values from the given tinyGLTF material into our VROMaterial, if any.
    processPBR(gModel, vroMat, gMat);

    // Process Normal textures
    std::shared_ptr<VROTexture> normalTexture = getTexture(gModel, gAdditionalMap, "normalTexture", false);
    if (normalTexture != nullptr) {
        vroMat->getNormal().setTexture(normalTexture);
        // Parse normal texture scale (default 1.0 per glTF spec)
        if (gAdditionalMap.find("normalTexture") != gAdditionalMap.end()) {
            const tinygltf::Parameter &normalParam = gAdditionalMap["normalTexture"];
            auto scaleIt = normalParam.json_double_value.find("scale");
            if (scaleIt != normalParam.json_double_value.end()) {
                vroMat->getNormal().setIntensity((float)scaleIt->second);
            }
        }
    }

    // Process Occlusion Textures
    std::shared_ptr<VROTexture> occlusionTexture = getTexture(gModel, gAdditionalMap, "occlusionTexture", false);
    if (occlusionTexture != nullptr) {
        vroMat->getAmbientOcclusion().setTexture(occlusionTexture);
        // Parse occlusion texture strength (default 1.0 per glTF spec)
        if (gAdditionalMap.find("occlusionTexture") != gAdditionalMap.end()) {
            const tinygltf::Parameter &occlusionParam = gAdditionalMap["occlusionTexture"];
            auto strengthIt = occlusionParam.json_double_value.find("strength");
            if (strengthIt != occlusionParam.json_double_value.end()) {
                vroMat->getAmbientOcclusion().setIntensity((float)strengthIt->second);
            }
        }
    }

    // Process GLTF transparency modes
    std::string mode = "OPAQUE";
    if (gAdditionalMap.find("alphaMode") != gAdditionalMap.end()) {
        mode = gAdditionalMap["alphaMode"].string_value;
    }

    /*
      The transparency mode alone does not decide whether the GPU blends.
      VROMaterial defaults _blendMode to Alpha, and bindProperties pushes that
      straight to the driver, so a material that never sets it is blended no
      matter what glTF declared. That default turns OPAQUE texels with a low
      alpha channel into holes, and gives a MASK material alpha testing AND
      alpha blending at once — order-dependent cards that drop in and out with
      view angle. glTF's alphaMode is the authority for both properties, so
      set them together and never leave the blend mode implicit.
    */
    if (VROStringUtil::strcmpinsensitive(mode, "OPAQUE")) {
        vroMat->setTransparencyMode(VROTransparencyMode::AOne);
        vroMat->setBlendMode(VROBlendMode::None);
        // OPAQUE ignores alpha: the base color's, the texture's and the vertex
        // colors' (a texture's alpha often holds something else).
        vroMat->setIgnoresDiffuseAlpha(true);
    } else if (VROStringUtil::strcmpinsensitive(mode, "MASK")) {
        vroMat->setTransparencyMode(VROTransparencyMode::Mask);
        // Parse alphaCutoff, default is 0.5 per glTF spec
        float alphaCutoff = 0.5f;
        if (gAdditionalMap.find("alphaCutoff") != gAdditionalMap.end()) {
            alphaCutoff = (float)gAdditionalMap["alphaCutoff"].Factor();
        }
        vroMat->setAlphaCutoff(alphaCutoff);
        /* A cutout is resolved by the discard, not by blending: keeping blend
           on is what makes hair strands sort against themselves. */
        vroMat->setBlendMode(VROBlendMode::None);
        // What passes the cutoff is opaque: the alpha decides only what is discarded.
        vroMat->setIgnoresDiffuseAlpha(true);
    } else if (VROStringUtil::strcmpinsensitive(mode, "BLEND")) {
        vroMat->setTransparencyMode(VROTransparencyMode::AOne);
        vroMat->setBlendMode(VROBlendMode::Alpha);
        // A blended surface does not write depth (as three.js, Babylon and Filament do
        // for glTF BLEND): it would hide whatever is drawn behind it later, such as a
        // decal that is nearly transparent hiding the mesh under it.
        vroMat->setWritesToDepthBuffer(false);
    }

    // Process emissive material properties
    // Emissive factor defaults to [0, 0, 0] (no emission)
    if (gAdditionalMap.find("emissiveFactor") != gAdditionalMap.end()) {
        std::vector<double> emissiveFactor = gAdditionalMap["emissiveFactor"].number_array;
        if (emissiveFactor.size() >= 3) {
            VROVector4f emissiveColor((float)emissiveFactor[0], (float)emissiveFactor[1],
                                      (float)emissiveFactor[2], 1.0f);
            vroMat->getEmission().setColor(emissiveColor);
        }
    }

    // Process emissive texture if present
    std::shared_ptr<VROTexture> emissiveTexture = getTexture(gModel, gAdditionalMap, "emissiveTexture", true);
    if (emissiveTexture != nullptr) {
        vroMat->getEmission().setTexture(emissiveTexture);
        // The emissive texture samples through its own KHR_texture_transform: a glow
        // map is often a small region of an atlas, placed apart from the base color.
        GLTFTextureTransform emissiveTransform = readTextureTransform(gAdditionalMap["emissiveTexture"]);
        if (emissiveTransform.present) {
            vroMat->getEmission().setContentsTransform(textureTransformMatrix(emissiveTransform));
        }
    }

    // Check for KHR_materials_unlit extension
    // Unlit materials ignore lighting and use baseColor directly
    if (gMat.extensions.find("KHR_materials_unlit") != gMat.extensions.end()) {
        vroMat->setLightingModel(VROLightingModel::Constant);
    }

    // doubleSided defaults to false, which is the Back cull mode VROMaterial opens on.
    // This tinygltf predates the typed Material fields, so every key it does not know
    // by name lands in additionalValues, a boolean in bool_value.
    if (gAdditionalMap.find("doubleSided") != gAdditionalMap.end() &&
        gAdditionalMap["doubleSided"].bool_value) {
        vroMat->setCullMode(VROCullMode::None);
    }

    vroMat->setName(gMat.name);
    return vroMat;
}

void VROGLTFLoader::processPBR(const tinygltf::Model &gModel, std::shared_ptr<VROMaterial> &vroMat, const tinygltf::Material &gMat) {
    std::map<std::string, tinygltf::Parameter> gPbrMap = gMat.pbrValues;
    if (gPbrMap.size() <= 0) {
        vroMat->setLightingModel(VROLightingModel::Lambert);
        return;
    }

    // Process PBR base color, defaults to white.
    VROVector4f color = VROVector4f(1, 1, 1, 1);
    if (gPbrMap.find("baseColorFactor") != gPbrMap.end()) {
        std::array<double, 4> vec4_color = gPbrMap["baseColorFactor"].ColorFactor();
        color = VROVector4f(vec4_color[0], vec4_color[1], vec4_color[2], vec4_color[3]);
    }
    vroMat->getDiffuse().setColor(color);

    // Process PBR metal factor, defaults to fully metallic.
    double metallicFactor = 1;
    if (gPbrMap.find("metallicFactor") != gPbrMap.end()) {
        metallicFactor = gPbrMap["metallicFactor"].Factor();
    }
    vroMat->getMetalness().setIntensity(metallicFactor);
    
    // Process PBR roughness factor, defaults to fully rough.
    double roughnessFactor = 1;
    if (gPbrMap.find("roughnessFactor") != gPbrMap.end()) {
        roughnessFactor = gPbrMap["roughnessFactor"].Factor();
    }
    vroMat->getRoughness().setIntensity(roughnessFactor);

    // Process a metallic / roughness texture if any, where metalness values are sampled from the
    // B channel and roughness values are sampled from the G channel.
    std::shared_ptr<VROTexture> metallicRoughnessTexture = getTexture(gModel, gPbrMap, "metallicRoughnessTexture", false);
    if (metallicRoughnessTexture != nullptr) {
        vroMat->getMetalness().setTexture(metallicRoughnessTexture);
        vroMat->getRoughness().setTexture(metallicRoughnessTexture);
    }
    else {
        vroMat->getMetalness().setColor({ (float) metallicFactor, 1.0, 1.0, 1.0 });
        vroMat->getRoughness().setColor({ (float) roughnessFactor, 1.0, 1.0, 1.0 });
    }

    // Grab the base color texture in sRGB space.
    std::shared_ptr<VROTexture> baseColorTexture = getTexture(gModel, gPbrMap, "baseColorTexture", true);
    if (baseColorTexture != nullptr) {
        vroMat->getDiffuse().setTexture(baseColorTexture);
    }
    vroMat->setLightingModel(VROLightingModel::PhysicallyBased);
}

std::shared_ptr<VROTexture> VROGLTFLoader::getTexture(const tinygltf::Model &gModel, std::map<std::string, tinygltf::Parameter> gPropMap,
                                                      std::string targetedTextureName, bool srgb) {
    if (gPropMap.find(targetedTextureName) == gPropMap.end()) {
        return nullptr;
    }

    int index = gPropMap[targetedTextureName].TextureIndex();
    if (index < 0) {
        return nullptr;
    }

    tinygltf::Texture gTexture = gModel.textures[index];
    return getTexture(gModel, gTexture, srgb);
}

namespace {

// KHR_texture_basisu: textures[i].extensions.KHR_texture_basisu.source is the
// index of a KTX2 image. Returns -1 when the texture does not use the extension.
int getBasisuImageIndex(const tinygltf::Texture &gTexture) {
    auto it = gTexture.extensions.find("KHR_texture_basisu");
    if (it == gTexture.extensions.end() || !it->second.IsObject()) {
        return -1;
    }
    const tinygltf::Value &source = it->second.Get("source");
    if (source.IsInt()) {
        return source.Get<int>();
    }
    if (source.IsNumber()) {
        const double index = source.Get<double>();
        if (std::isfinite(index) && index >= 0 && index <= (double) std::numeric_limits<int>::max()) {
            return (int) index;
        }
    }
    return -1;
}

// A KTX2 file starts with «KTX 20», whatever the glTF says its mimeType is.
bool isKTX2(const std::vector<unsigned char> &bytes) {
    static const unsigned char kMagic[12] = { 0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n' };
    return bytes.size() >= sizeof(kMagic) && memcmp(bytes.data(), kMagic, sizeof(kMagic)) == 0;
}

} // namespace

std::shared_ptr<VROTexture> VROGLTFLoader::getTexture(const tinygltf::Model &gModel, const tinygltf::Texture &gTexture, bool srgb){
    // Prefer the KTX2 image of KHR_texture_basisu. texture.source, when present
    // beside it, is the fallback the extension defines for loaders that cannot
    // transcode, so it is used only if the KTX2 image fails.
    const int basisuIndex = getBasisuImageIndex(gTexture);
    if (basisuIndex >= 0) {
        std::shared_ptr<VROTexture> texture = getKTX2Texture(gModel, gTexture, basisuIndex, srgb,
                                                             gTexture.source >= 0);
        if (texture != nullptr || gTexture.source < 0) {
            return texture;
        }
    }

    int imageIndex = gTexture.source;
    if (imageIndex < 0 || imageIndex >= (int) gModel.images.size()){
        perr("Attempted to grab an invalid GTLF texture source.");
        return nullptr;
    }

    // Return the texture if we had already previously processed and cached this image.
    if (VROGLTFLoader::_textureCache.find(VROStringUtil::toString(imageIndex)) != VROGLTFLoader::_textureCache.end()){
        std::string key = VROStringUtil::toString(imageIndex);
        return VROGLTFLoader::_textureCache[key];
    }

    // Grab the GLTF image data of for this texture. By reference: the encoded
    // bytes are decoded straight out of the model, never copied first.
    const tinygltf::Image &gImg = gModel.images[imageIndex];
    const std::string &imgName = gImg.name;

    // A KTX2 image named directly by texture.source (no extension) still goes
    // through the transcoder: the platform image decoders cannot read it.
    if (isKTX2(gImg.rawByteVec)) {
        return getKTX2Texture(gModel, gTexture, imageIndex, srgb, false);
    }

    // Decode the GLTF image data / raw bytes into a VROImage data.
    std::shared_ptr<VROImage> image = VROPlatformLoadImageWithBufferedData(gImg.rawByteVec, VROTextureInternalFormat::RGBA8);
    if (image == nullptr){
        perr("Error when parsing texture for image %s.", imgName.c_str());
        return nullptr;
    }

    // Use the VROImage data to create a VROTexture, with parsed GLTF Sampler properties.
    std::shared_ptr<VROTexture> texture = std::make_shared<VROTexture>(srgb, VROMipmapMode::Runtime, image);
    applySampler(gModel, gTexture, texture);

    // Cache a copy of the created texture as other elements may also refer to it.
    std::string key = VROStringUtil::toString(imageIndex);
    VROGLTFLoader::_textureCache[key] = texture;
    return texture;
}

std::shared_ptr<VROTexture> VROGLTFLoader::getKTX2Texture(const tinygltf::Model &gModel, const tinygltf::Texture &gTexture,
                                                          int imageIndex, bool srgb, bool hasFallback) {
    if (imageIndex >= (int) gModel.images.size()) {
        pwarn("glTF KHR_texture_basisu: image %d does not exist (%d images)%s", imageIndex,
              (int) gModel.images.size(), hasFallback ? "; using the fallback image" : "");
        return nullptr;
    }

    // The colour space is part of the decoded texture, so the same image used as
    // both sRGB and linear (unusual, but legal) gets one entry per space.
    const std::string key = "ktx2:" + VROStringUtil::toString(imageIndex) + (srgb ? ":srgb" : ":linear");
    auto cached = VROGLTFLoader::_textureCache.find(key);
    if (cached != VROGLTFLoader::_textureCache.end()) {
        return cached->second;
    }

    const tinygltf::Image &gImg = gModel.images[imageIndex];
    const VROKTX2Target target = VROKTX2Texture::chooseTarget();
    std::string summary;
    std::string error;
    std::shared_ptr<VROTexture> texture = VROKTX2Texture::createTexture(gImg.rawByteVec, srgb, target,
                                                                        &summary, &error);
    if (texture == nullptr) {
        pwarn("glTF KHR_texture_basisu: image %d '%s' not decoded: %s; %s", imageIndex, gImg.name.c_str(),
              error.c_str(), hasFallback ? "using the fallback image" : "material keeps its base colour only");
        // Cache the failure too, so other slots using this image neither
        // transcode it again nor repeat the warning.
        VROGLTFLoader::_textureCache[key] = nullptr;
        return nullptr;
    }
    pinfo("glTF KHR_texture_basisu: image %d '%s' decoded: %s", imageIndex, gImg.name.c_str(), summary.c_str());

    applySampler(gModel, gTexture, texture);
    VROGLTFLoader::_textureCache[key] = texture;
    return texture;
}

void VROGLTFLoader::applySampler(const tinygltf::Model &gModel, const tinygltf::Texture &gTexture,
                                 std::shared_ptr<VROTexture> &texture) {
    int samplerIndex = gTexture.sampler;
    if (samplerIndex >= 0 && samplerIndex < (int) gModel.samplers.size()) {
        const tinygltf::Sampler &sampler = gModel.samplers[samplerIndex];
        texture->setWrapS(getWrappingMode(sampler.wrapS));
        texture->setWrapT(getWrappingMode(sampler.wrapT));
        texture->setMagnificationFilter(getFilterMode(sampler.magFilter));
        texture->setMinificationFilter(getFilterMode(sampler.minFilter));
        texture->setMipFilter(getMipFilterMode(sampler.minFilter));
    } else {
        texture->setWrapS(VROWrapMode::Repeat);
        texture->setWrapT(VROWrapMode::Repeat);
        texture->setMagnificationFilter(VROFilterMode::Linear);
        texture->setMinificationFilter(VROFilterMode::Linear);
        texture->setMipFilter(VROFilterMode::Linear);
    }
}

VROMatrix4f VROGLTFLoader::getTransformOfNode(const tinygltf::Model &gModel, int nodeIndex) {
    tinygltf::Node gNode = gModel.nodes[nodeIndex];

    // Grab the main transformations for this node.
    std::vector<double> gScale = gNode.scale;
    std::vector<double> gPos = gNode.translation;
    std::vector<double> gRot = gNode.rotation;
    VROVector3f pos = gPos.size() > 0 ? VROVector3f(gPos[0], gPos[1], gPos[2]) : VROVector3f();
    VROVector3f scale = gScale.size() > 0 ? VROVector3f(gScale[0], gScale[1], gScale[2]) : VROVector3f(1,1,1);
    VROQuaternion rot = gRot.size() > 0 ? VROQuaternion(gRot[0], gRot[1], gRot[2], gRot[3]) : VROQuaternion();

    // If a transformation matrix is provided, we use that instead.
    std::vector<double> gMat = gNode.matrix;
    if (gMat.size() > 0) {
        std::vector<float> gFloatMatrix;
        for (int i = 0; i < 16; i ++) {
            gFloatMatrix.push_back((float)gMat[i]);
        }
        VROMatrix4f mat = VROMatrix4f(&gFloatMatrix[0]);
        pos = mat.extractTranslation();
        scale = mat.extractScale();
        rot = mat.extractRotation(scale);
    }

    // Compose T * R * S in the correct order (matching glTF spec and sampleNodeLocal in processSkeletalTransformsForFrame).
    // scale() then left-multiply by R (R * S), then translate column (T * R * S).
    VROMatrix4f localTransform;
    localTransform.scale(scale.x, scale.y, scale.z);     // S
    localTransform = rot.getMatrix() * localTransform;    // R * S
    localTransform.translate(pos);                        // T * R * S
    return localTransform;
}
