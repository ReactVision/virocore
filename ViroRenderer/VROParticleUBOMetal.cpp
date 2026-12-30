//
//  VROParticleUBOMetal.cpp
//  ViroRenderer
//
//  Metal path for particle instanced rendering.

#include "VROParticleUBOMetal.h"
#if VRO_METAL

#include "VROParticle.h"
#include "VROShaderModifier.h"
#include "VRODriverMetal.h"
#include "VROMatrix4f.h"
#include "VROLog.h"
#include <string>
#include <vector>
#include <cmath>

// Matches the constants in VROParticleUBO.h — keep in sync.
static const int kMaxParticlesPerUBO    = 180;
static const int kMaxFloatsPerTransform = 16;
static const int kMaxFloatsPerColor     = 4;

// Buffer indices in ViroShadersSource.txt for the Constant lighting functions.
static const int kParticleTransformBufferIndex = 7;
static const int kParticleColorBufferIndex     = 7;   // fragment stage

std::shared_ptr<VROParticleUBOMetal> VROParticleUBOMetal::create(std::shared_ptr<VRODriver> &driver) {
    VRODriverMetal &metal = (VRODriverMetal &)(*driver);
    return std::make_shared<VROParticleUBOMetal>(metal.getDevice());
}

VROParticleUBOMetal::VROParticleUBOMetal(id<MTLDevice> device) : _device(device), _encoder(nil) {
    _lastKnownBoundingBox = VROBoundingBox(0, 0, 0, 0, 0, 0);
}

VROParticleUBOMetal::~VROParticleUBOMetal() {
}

// ---------------------------------------------------------------------------
// Shader modifiers
// ---------------------------------------------------------------------------

std::vector<std::shared_ptr<VROShaderModifier>> VROParticleUBOMetal::createInstanceShaderModifier() {
    std::vector<std::shared_ptr<VROShaderModifier>> modifiers;

    // Geometry modifier — override model_matrix so v_position (world-space) is correct.
    // Injected at #pragma geometry_modifier_body.
    // particle_transforms [[buffer(7)]] and v_instance_id [[instance_id]] are declared
    // in the constant_lighting_vertex function signature in ViroShadersSource.txt.
    std::vector<std::string> geomCode = {
        "_transforms.model_matrix = particle_transforms[v_instance_id];"
    };
    auto geomModifier = std::make_shared<VROShaderModifier>(VROShaderEntryPoint::Geometry, geomCode);
    geomModifier->setName("particle_geom");
    modifiers.push_back(geomModifier);

    // Vertex modifier — recompute clip-space position from the per-particle transform.
    // view.modelview_projection_matrix is a CPU uniform (proj×view×node_model) and does
    // NOT pick up the overridden model_matrix, so we must rebuild MVP here.
    // Injected at #pragma vertex_modifier_body.
    std::vector<std::string> vertCode = {
        "_vertex.position = view.projection_matrix * (view.view_matrix * particle_transforms[v_instance_id]) * float4(_geometry.position, 1.0);"
    };
    auto vertModifier = std::make_shared<VROShaderModifier>(VROShaderEntryPoint::Vertex, vertCode);
    vertModifier->setName("particle_vert");
    modifiers.push_back(vertModifier);

    // Surface modifier — apply per-particle color tint.
    // Sentinel: colorCurrent.x == -1.0 means no tint override.
    // particle_colors [[buffer(7)]] (fragment) and in.instance_id [[flat]] are declared
    // in the fragment function signature and VROConstantLightingVertexOut respectively.
    std::vector<std::string> surfCode = {
        "float4 _pc = particle_colors[in.instance_id];",
        "if (_pc.x != -1.0 && _surface.diffuse_color.a != 0.0) {",
        "    float4 _dest = _surface.diffuse_color;",
        "    float4 _final = _pc * _pc.w + _dest * (1.0 - _pc.w);",
        "    _surface.diffuse_color = float4(_final.xyz, _surface.diffuse_color.a);",
        "}",
        "_surface.alpha = _surface.alpha * _pc.w;"
    };
    auto surfModifier = std::make_shared<VROShaderModifier>(VROShaderEntryPoint::Surface, surfCode);
    surfModifier->setName("particle_surf");
    modifiers.push_back(surfModifier);

    return modifiers;
}

// ---------------------------------------------------------------------------
// VROInstancedUBO interface
// ---------------------------------------------------------------------------

int VROParticleUBOMetal::getNumberOfDrawCalls() {
    if (_lastKnownParticles.empty()) {
        return 0;
    }
    return (int)std::ceil((float)_lastKnownParticles.size() / kMaxParticlesPerUBO);
}

int VROParticleUBOMetal::bindDrawData(int drawCallIndex) {
    if (_lastKnownParticles.empty() || !_encoder) {
        return 0;
    }

    int start = drawCallIndex * kMaxParticlesPerUBO;
    int end   = std::min(start + kMaxParticlesPerUBO, (int)_lastKnownParticles.size());
    int count = end - start;

    // A new buffer for each window: the draws of one frame, and of the frames in flight,
    // are all executed later, so none may overwrite what another reads.
    id<MTLBuffer> transforms = [_device newBufferWithLength:count * kMaxFloatsPerTransform * sizeof(float)
                                                    options:MTLResourceStorageModeShared];
    transforms.label = @"VROParticleUBOMetal_transforms";
    float *vDst = static_cast<float *>([transforms contents]);
    float colors[kMaxParticlesPerUBO * kMaxFloatsPerColor];
    for (int i = 0; i < count; i++) {
        const VROParticle &particle = _lastKnownParticles[start + i];
        memcpy(vDst + i * kMaxFloatsPerTransform,
               particle.currentWorldTransform.getArray(),
               kMaxFloatsPerTransform * sizeof(float));
        colors[i * kMaxFloatsPerColor + 0] = particle.colorCurrent.x;
        colors[i * kMaxFloatsPerColor + 1] = particle.colorCurrent.y;
        colors[i * kMaxFloatsPerColor + 2] = particle.colorCurrent.z;
        colors[i * kMaxFloatsPerColor + 3] = particle.colorCurrent.w;
    }

    [_encoder setVertexBuffer:transforms offset:0 atIndex:kParticleTransformBufferIndex];
    [_encoder setFragmentBytes:colors
                        length:count * kMaxFloatsPerColor * sizeof(float)
                       atIndex:kParticleColorBufferIndex];
    [transforms release];

    return count;
}

VROBoundingBox VROParticleUBOMetal::getInstancedBoundingBox() {
    return _lastKnownBoundingBox;
}

void VROParticleUBOMetal::update(std::vector<VROParticle> &particles, VROBoundingBox &box) {
    _lastKnownParticles   = particles;
    _lastKnownBoundingBox = box;
}

#endif  // VRO_METAL
