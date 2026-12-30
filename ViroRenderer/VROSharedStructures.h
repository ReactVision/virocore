//
//  VROSharedStructures.h
//  ViroRenderer
//
//  Created by Raj Advani on 10/13/15.
//  Copyright (c) 2015 Raj Advani. All rights reserved.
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

#ifndef VROSharedStructures_h
#define VROSharedStructures_h

#include "VRODefines.h"
#if VRO_METAL

#include <simd/simd.h>

/*
 Fragment binding contract for material textures. VROMaterialSubstrateMetal
 lists a material's textures in order; VROGeometrySubstrateMetal binds texture
 n at [[ texture(n) ]] and that texture's own MTLSamplerState (wrap and filter
 modes from its VROTexture) at [[ sampler(n) ]]. Slots 0..3 are material
 textures; 4 is the shadow map and 5..7 the IBL maps, which sample through
 shader-constant samplers.
 */
#define VRO_MATERIAL_TEXTURE_SLOTS 4

typedef struct {
    int type;
    vector_float3 position;
    vector_float3 direction;
    vector_float3 color;
    
    float attenuation_start_distance;
    float attenuation_end_distance;
    float attenuation_falloff_exp;
    
    // cosines of the half angles of the spot's cones, as in VROLightingUBO
    float spot_inner_angle;
    float spot_outer_angle;

    // Photometric intensity, used by the physically based model to turn a colour into
    // radiance. The Lambert/Phong/Blinn models ignore it.
    float intensity;

    // Shadowing. shadow_map_index is the slice of the shadow map texture array this
    // light rendered into, or -1 when the light casts no shadow.
    int   shadow_map_index;
    float shadow_bias;
    float shadow_opacity;
} VROLightUniforms;

typedef struct {
    matrix_float4x4 modelview_projection_matrix;
    matrix_float4x4 modelview_matrix;
    matrix_float4x4 model_matrix;
    matrix_float4x4 normal_matrix;
    matrix_float4x4 view_matrix;
    matrix_float4x4 projection_matrix;
    vector_float3   camera_position;
} VROViewUniforms;

typedef struct {
    simd_float4    diffuse_surface_color;
    float            diffuse_intensity;
    float            shininess;
    float            alpha;
    float            roughness;
    float            metalness;
    float            ao;

    // Written to the HDR target's extra colour attachments when the choreographer runs
    // the HDR path. tone_mapping_mask is 1 for a material that should be tone-mapped and
    // 0 otherwise; bloom_threshold is negative when the material contributes no bloom.
    float            tone_mapping_mask;
    float            bloom_threshold;
    float            post_process_mask;

    // Fragments with less alpha are discarded. Zero unless the material's transparency
    // mode is Mask.
    float            alpha_cutoff;

    // glTF KHR_texture_transform, applied to the texture coordinates in the vertex
    // stage (identity when the material has none), and the emissive colour the PBR
    // path adds to its output.
    matrix_float4x4  texture_transform;
    vector_float3    emissive_color;
    int              ignores_diffuse_alpha;

    // PBR maps (pbr_lighting_fragment_maps): which are bound (VROPBRMap bits), and the
    // factors glTF scales them by. The emissive map has its own texture transform.
    int              pbr_maps;
    float            metalness_intensity;
    float            roughness_intensity;
    float            normal_scale;
    float            ao_strength;
    matrix_float4x4  emissive_texture_transform;
} VROMaterialUniforms;

// Bits of VROMaterialUniforms.pbr_maps.
#define VRO_PBR_MAP_BASE       1
#define VRO_PBR_MAP_NORMAL     2
#define VRO_PBR_MAP_METAL_ROUGH 4
#define VRO_PBR_MAP_AO         8
#define VRO_PBR_MAP_EMISSIVE   16

// The structures that shader modifiers read and write, with the fields and types that the
// GLSL shaders give them.
typedef struct {
    simd_float3 position;
    simd_float3 normal;
    simd_float2 texcoord;
    simd_float4 color;
    simd_float4 tangent;
    simd_float4 bone_weights;
    simd_uint4  bone_indices;
} VROShaderGeometry;

typedef struct {
    simd_float4 position;
} VROShaderVertex;

typedef struct {
    simd_float4 diffuse_color;
    simd_float2 diffuse_texcoord;
    float       diffuse_intensity;
    float       shininess;
    simd_float3 specular_color;
    simd_float2 specular_texcoord;
    float       roughness;
    float       roughness_intensity;
    float       metalness;
    float       metalness_intensity;
    float       ao;
    float       alpha;
    simd_float3 normal;
    simd_float3 position;
    simd_float3 view;
} VROSurface;

typedef struct {
    simd_float4x4 model_matrix;
    simd_float4x4 view_matrix;
    simd_float4x4 projection_matrix;
    simd_float4x4 normal_matrix;
    simd_float4x4 modelview_matrix;
} VROTransforms;

typedef struct {
    vector_float3    ambient_light_color;
    VROLightUniforms lights[8];
    int              num_lights;

    // Per-light shadow transforms, indexed the same way as lights[]. The vertex stage
    // uses them to project each vertex into every shadow-casting light's clip space.
    matrix_float4x4  shadow_view_matrices[8];
    matrix_float4x4  shadow_projection_matrices[8];

    // Non-zero once VROIBLPreprocess has produced the irradiance, prefiltered and BRDF
    // maps. Until then the physically based model falls back to a flat ambient term,
    // because the bound IBL textures are 1x1 placeholders.
    int              has_ibl;
} VROSceneLightingUniforms;

typedef struct {
    float texcoord_scale;
} VRODistortionUniforms;

#endif
#endif /* SharedStructures_h */

