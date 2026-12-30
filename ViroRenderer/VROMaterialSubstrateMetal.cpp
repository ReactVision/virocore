//
//  VROMaterialSubstrateMetal.cpp
//  ViroRenderer
//
//  Created by Raj Advani on 11/30/15.
//  Copyright © 2015 Viro Media. All rights reserved.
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

#include "VROMaterialSubstrateMetal.h"
#if VRO_METAL

#include "VROSharedStructures.h"
#include "VROImageUtil.h"
#include "VROMetalUtils.h"
#include "VROShaderModifier.h"
#include "VRODriverMetal.h"
#include "VROMatrix4f.h"
#include "VROLight.h"
#include "VROMath.h"
#include "VROAllocationTracker.h"
#include "VROSortKey.h"
#include "VRORenderContext.h"
#include <algorithm>
#include <tuple>

static std::map<std::string, std::shared_ptr<VROMetalShader>> _sharedPrograms;

// The most lights VROSceneLightingUniforms holds.
static const int kMaxLights = 8;

// Textures that shader modifiers declare come after the PBR maps, up to the last sampler
// index Metal has.
static const size_t kFirstModifierTexture = 12;
static const size_t kMaxModifierTextures  = 4;

std::shared_ptr<VROMetalShader> VROMaterialSubstrateMetal::getPooledShader(std::string vertexShader,
                                                                           std::string fragmentShader,
                                                                           id <MTLLibrary> library) {
    // Include the library address in the key so static-library and dynamic-library variants
    // (which have different function objects despite the same name) never share a cache entry.
    // Without this, skinned materials would get the cached static-library vertex function
    // that lacks the #pragma geometry_modifier_body injection.
    std::string name = vertexShader + "_" + fragmentShader + "_" + std::to_string((uintptr_t)(void*)library);

    std::map<std::string, std::shared_ptr<VROMetalShader>>::iterator it = _sharedPrograms.find(name);
    if (it == _sharedPrograms.end()) {
        id <MTLFunction> vertexProgram = [library newFunctionWithName:[NSString stringWithUTF8String:vertexShader.c_str()]];
        id <MTLFunction> fragmentProgram = [library newFunctionWithName:[NSString stringWithUTF8String:fragmentShader.c_str()]];
        
        std::shared_ptr<VROMetalShader> program = std::make_shared<VROMetalShader>(vertexProgram, fragmentProgram);
        _sharedPrograms[name] = program;
        
        return program;
    }
    else {
        return it->second;
    }
}

id <MTLFunction> VROMaterialSubstrateMetal::getPooledFunction(const std::string &name, id <MTLLibrary> library) {
    static std::map<std::pair<const void *, std::string>, id <MTLFunction>> functions;
    if (!library) {
        return nil;
    }
    const std::pair<const void *, std::string> key = { (const void *)library, name };
    auto it = functions.find(key);
    if (it != functions.end()) {
        return it->second;
    }
    id <MTLFunction> function = [library newFunctionWithName:[NSString stringWithUTF8String:name.c_str()]];
    if (!function) {
        perr("Metal shader function '%s' is missing from the library", name.c_str());
    }
    functions[key] = function;
    return function;
}

id <MTLFunction> VROMaterialSubstrateMetal::getFragmentProgramForAttachments(int colorAttachmentCount) {
    // Single-attachment targets are specialised too, with every constant false:
    // VROLightingFragmentOut declares its extra attachments with `function_constant`, and
    // Metal asserts when a pipeline is built from a function whose constants have no value.
    //
    // Shared by every material using the function, so materials that change often do not
    // make the geometry build new pipelines for the same shaders.
    static std::map<std::tuple<const void *, std::string, int>, id <MTLFunction>> functions;
    const std::tuple<const void *, std::string, int> key =
        std::make_tuple((const void *)_programLibrary, _fragmentProgramName, colorAttachmentCount);
    auto it = functions.find(key);
    if (it != functions.end()) {
        return it->second;
    }
    if (!_programLibrary || _fragmentProgramName.empty()) {
        return nil;
    }

    // Function constant indices must match the declarations in Shaders.metal:
    //   0 = tone-mapping mask (attachment 1)
    //   1 = bloom             (attachment 2)
    //   2 = post-process mask (attachment 3)
    bool hasToneMappingMask = colorAttachmentCount > 1;
    bool hasBloom           = colorAttachmentCount > 2;
    bool hasPostProcessMask = colorAttachmentCount > 3;

    MTLFunctionConstantValues *constants = [MTLFunctionConstantValues new];
    [constants setConstantValue:&hasToneMappingMask type:MTLDataTypeBool atIndex:0];
    [constants setConstantValue:&hasBloom           type:MTLDataTypeBool atIndex:1];
    [constants setConstantValue:&hasPostProcessMask type:MTLDataTypeBool atIndex:2];

    NSError *error = nil;
    id <MTLFunction> specialized =
        [_programLibrary newFunctionWithName:[NSString stringWithUTF8String:_fragmentProgramName.c_str()]
                             constantValues:constants
                                      error:&error];
    [constants release];

    if (!specialized) {
        perr("VROMaterialSubstrateMetal: could not specialise '%s' for %d attachments: %s",
              _fragmentProgramName.c_str(), colorAttachmentCount,
              error ? [[error localizedDescription] UTF8String] : "unknown");
    }
    functions[key] = specialized;
    return specialized;
}

VROMaterialSubstrateMetal::VROMaterialSubstrateMetal(const VROMaterial &material,
                                                     VRODriverMetal &driver) :
    _material(material),
    _lightingModel(material.getLightingModel()),
    _programLibrary(driver.getLibrary()) {

    if (!material.getShaderModifiers().empty()) {
        _modifierTranslator.reset(new VROMetalShaderTranslator(material.getShaderModifiers()));
        // The unmodified shaders still draw the material, without the modifiers' effect.
        id <MTLLibrary> modified = getModifiedLibrary(material.getShaderModifiers(), driver);
        if (modified) {
            _programLibrary = modified;
        }
        if (_modifierTranslator->getSamplers().size() > kMaxModifierTextures) {
            perr("Shader modifiers of one material can declare %d textures", (int)kMaxModifierTextures);
        }
    }
    loadLightingModel(material);

    ALLOCATION_TRACKER_ADD(MaterialSubstrates, 1);
}

VROMaterialSubstrateMetal::~VROMaterialSubstrateMetal() {
    ALLOCATION_TRACKER_SUB(MaterialSubstrates, 1);
}

void VROMaterialSubstrateMetal::loadLightingModel(const VROMaterial &material) {
    _textures.clear();
    _indexedTextures.clear();
    switch (_lightingModel) {
        case VROLightingModel::Constant:
            loadConstantLighting(material);
            break;
        case VROLightingModel::Blinn:
            loadBlinnLighting(material);
            break;
        case VROLightingModel::Lambert:
            loadLambertLighting(material);
            break;
        case VROLightingModel::Phong:
            loadPhongLighting(material);
            break;
        case VROLightingModel::PhysicallyBased:
            loadPBRLighting(material);
            break;
    }
    if (_modifierTranslator) {
        const std::vector<std::string> &samplers = _modifierTranslator->getSamplers();
        const auto &uniformTextures = material.getShaderUniformTextures();
        for (size_t i = 0; i < samplers.size() && i < kMaxModifierTextures; i++) {
            auto it = uniformTextures.find(samplers[i]);
            _indexedTextures.push_back({ (int)(kFirstModifierTexture + i),
                                         it == uniformTextures.end() ? nullptr : it->second });
        }
    }
    _program = getPooledShader(_vertexProgramName, _fragmentProgramName, _programLibrary);
}

id <MTLLibrary> VROMaterialSubstrateMetal::getModifiedLibrary(
        const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers, VRODriverMetal &driver) {
    for (const std::shared_ptr<VROShaderModifier> &modifier : modifiers) {
        if (modifier->requiresSceneDepth() || modifier->requiresCameraTexture()) {
            // Unsupported here: the Metal shader functions declare neither texture.
            perr("Shader modifier '%s' samples the scene depth or the camera image, which the Metal "
                 "renderer does not give to modifiers", modifier->getName().c_str());
        }
        if (modifier->getEntryPoint() == VROShaderEntryPoint::LightingModel || !modifier->getVaryings().empty()) {
            // The Metal shaders compute their lights in one function per model, and a
            // modifier cannot add a member to the structure between the two stages.
            perr("Shader modifier '%s' changes the lighting model or passes varyings, which the Metal "
                 "renderer does not support", modifier->getName().c_str());
        }
    }
    std::string source = driver.getLibrarySource();
    if (source.empty()) {
        perr("Shader modifiers need the Metal shader source, which was not found in the app");
        return nil;
    }
    inflateModifiers(source, modifiers);

    // Compiling takes many milliseconds, and materials with the same modifiers are common:
    // every portal background, every particle emitter, and any material whose substrate is
    // rebuilt because a colour changed.
    static std::map<std::string, id <MTLLibrary>> libraries;
    auto it = libraries.find(source);
    if (it != libraries.end()) {
        return it->second;
    }
    id <MTLLibrary> library = driver.newLibraryWithSource(source);
    libraries[source] = library;
    return library;
}

// Give every fragment function the textures that the modifiers declare. The same index is
// used for the texture and its sampler, as for the material's own textures.
static void addTextureParameters(std::string &source, const std::vector<std::string> &samplers) {
    static const std::string anchor = "constant VROCustomUniforms &_custom [[ buffer(3) ]],";
    std::string parameters;
    for (size_t i = 0; i < samplers.size(); i++) {
        const std::string index = std::to_string(kFirstModifierTexture + i);
        parameters += "\n texture2d<float> " + samplers[i] + " [[ texture(" + index + ") ]], " +
                      "sampler " + samplers[i] + "_sampler [[ sampler(" + index + ") ]],";
    }
    if (parameters.empty()) {
        return;
    }
    size_t position = 0;
    while ((position = source.find(anchor, position)) != std::string::npos) {
        const size_t fragment = source.rfind("\nfragment ", position);
        const size_t vertex   = source.rfind("\nvertex ", position);
        position += anchor.size();
        if (fragment != std::string::npos && (vertex == std::string::npos || fragment > vertex)) {
            source.insert(position, parameters);
            position += parameters.size();
        }
    }
}

void VROMaterialSubstrateMetal::inflateModifiers(std::string &source,
                                                 const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers) const {
    VROStringUtil::replaceAll(source, "struct VROCustomUniforms {",
                              std::string(VROMetalShaderTranslator::supportSource()) + "struct VROCustomUniforms {");
    addTextureParameters(source, _modifierTranslator->getSamplers());
    if (std::any_of(modifiers.begin(), modifiers.end(), [](const std::shared_ptr<VROShaderModifier> &modifier) {
        return modifier->getEntryPoint() == VROShaderEntryPoint::Geometry &&
               modifier->getBodySource().find("_transforms.") != std::string::npos;
    })) {
        VROStringUtil::replaceAll(source, "kVROModifiesTransforms = false", "kVROModifiesTransforms = true");
    }

    // Several modifiers can share an entry point. Each gets a scope of its own.
    std::map<std::string, std::string> bodies;
    for (const std::shared_ptr<VROShaderModifier> &modifier : modifiers) {
        bodies[modifier->getDirective(VROShaderSection::Body)] +=
            "\n{ // " + modifier->getName() + "\n" + _modifierTranslator->translate(modifier, "_custom") + "\n}\n";
    }
    for (const auto &body : bodies) {
        VROStringUtil::replaceAll(source, body.first, body.second);
    }
}

void VROMaterialSubstrateMetal::loadConstantLighting(const VROMaterial &material) {
    
    
    std::string vertexProgram = "constant_lighting_vertex";
    std::string fragmentProgram;
    
    VROMaterialVisual &diffuse = material.getDiffuse();

    if (diffuse.getTextureType() == VROTextureType::None) {
        fragmentProgram = "constant_lighting_fragment_c";
    }
    else if (diffuse.getTextureType() == VROTextureType::Texture2D) {
        _textures.push_back(diffuse.getTexture());
        fragmentProgram = "constant_lighting_fragment_t";
    }
    else {
        _textures.push_back(diffuse.getTexture());
        fragmentProgram = "constant_lighting_fragment_q";
    }
    
    _vertexProgramName = vertexProgram;
    _fragmentProgramName = fragmentProgram;
}

void VROMaterialSubstrateMetal::loadLambertLighting(const VROMaterial &material) {
    
    std::string vertexProgram = "lambert_lighting_vertex";
    std::string fragmentProgram;
    
    VROMaterialVisual &diffuse = material.getDiffuse();
    VROMaterialVisual &reflective = material.getReflective();
    
    if (diffuse.getTextureType() == VROTextureType::None) {
        if (reflective.getTextureType() == VROTextureType::TextureCube) {
            _textures.push_back(reflective.getTexture());
            fragmentProgram = "lambert_lighting_fragment_c_reflect";
        }
        else {
            fragmentProgram = "lambert_lighting_fragment_c";
        }
    }
    else {
        _textures.push_back(diffuse.getTexture());
        
        if (reflective.getTextureType() == VROTextureType::TextureCube) {
            _textures.push_back(reflective.getTexture());
            fragmentProgram = "lambert_lighting_fragment_t_reflect";
        }
        else {
            fragmentProgram = "lambert_lighting_fragment_t";
        }
    }
    
    _vertexProgramName = vertexProgram;
    _fragmentProgramName = fragmentProgram;
}

void VROMaterialSubstrateMetal::loadPhongLighting(const VROMaterial &material) {
    
    /*
     If there's no specular map, then we fall back to Lambert lighting.
     */
    VROMaterialVisual &specular = material.getSpecular();
    if (specular.getTextureType() != VROTextureType::Texture2D) {
        loadLambertLighting(material);
        return;
    }
    
    std::string vertexProgram = "phong_lighting_vertex";
    std::string fragmentProgram;
    
    VROMaterialVisual &diffuse = material.getDiffuse();
    VROMaterialVisual &reflective = material.getReflective();
    
    if (diffuse.getTextureType() == VROTextureType::None) {
        _textures.push_back(specular.getTexture());
        
        if (reflective.getTextureType() == VROTextureType::TextureCube) {
            _textures.push_back(reflective.getTexture());
            fragmentProgram = "phong_lighting_fragment_c_reflect";
        }
        else {
            fragmentProgram = "phong_lighting_fragment_c";
        }
    }
    else {
        _textures.push_back(diffuse.getTexture());
        _textures.push_back(specular.getTexture());
        
        if (reflective.getTextureType() == VROTextureType::TextureCube) {
            _textures.push_back(reflective.getTexture());
            fragmentProgram = "phong_lighting_fragment_t_reflect";
        }
        else {
            fragmentProgram = "phong_lighting_fragment_t";
        }
    }
    
    _vertexProgramName = vertexProgram;
    _fragmentProgramName = fragmentProgram;
}

int VROMaterialSubstrateMetal::pbrMaps(const VROMaterial &material) {
    // Which PBR maps a material has. Occlusion on a second UV set is left out: the Metal
    // path reads one set of texture coordinates.
    int maps = 0;
    if (material.getDiffuse().getTextureType() == VROTextureType::Texture2D) maps |= VRO_PBR_MAP_BASE;
    if (material.getNormal().getTextureType() == VROTextureType::Texture2D) maps |= VRO_PBR_MAP_NORMAL;
    if (material.getRoughness().getTextureType() == VROTextureType::Texture2D ||
        material.getMetalness().getTextureType() == VROTextureType::Texture2D) maps |= VRO_PBR_MAP_METAL_ROUGH;
    if (material.getAmbientOcclusion().getTextureType() == VROTextureType::Texture2D &&
        material.getAmbientOcclusion().getTexcoordSet() == 0) maps |= VRO_PBR_MAP_AO;
    if (material.getEmission().getTextureType() == VROTextureType::Texture2D) maps |= VRO_PBR_MAP_EMISSIVE;
    return maps;
}

void VROMaterialSubstrateMetal::loadPBRLighting(const VROMaterial &material) {
    std::string vertexProgram = "pbr_lighting_vertex";
    std::string fragmentProgram;

    VROMaterialVisual &diffuse = material.getDiffuse();
    int maps = pbrMaps(material);
    if ((maps & ~VRO_PBR_MAP_BASE) != 0) {
        // glTF maps: the base color at 0 (blank when absent), the others at 8-11.
        fragmentProgram = "pbr_lighting_fragment_maps";
        std::shared_ptr<VROTexture> blank = getBlankTexture(VROTextureType::Texture2D);
        auto mapOrBlank = [&](VROMaterialVisual &visual, int bit) {
            return (maps & bit) ? visual.getTexture() : blank;
        };
        _textures.push_back(mapOrBlank(diffuse, VRO_PBR_MAP_BASE));
        _indexedTextures.push_back({ 8,  mapOrBlank(material.getNormal(), VRO_PBR_MAP_NORMAL) });
        _indexedTextures.push_back({ 9,  mapOrBlank(material.getRoughness(), VRO_PBR_MAP_METAL_ROUGH) });
        _indexedTextures.push_back({ 10, mapOrBlank(material.getAmbientOcclusion(), VRO_PBR_MAP_AO) });
        _indexedTextures.push_back({ 11, mapOrBlank(material.getEmission(), VRO_PBR_MAP_EMISSIVE) });
    } else if (diffuse.getTextureType() == VROTextureType::None) {
        fragmentProgram = "pbr_lighting_fragment_c";
    } else {
        fragmentProgram = "pbr_lighting_fragment_t";
        _textures.push_back(diffuse.getTexture());
    }

    _vertexProgramName = vertexProgram;
    _fragmentProgramName = fragmentProgram;
}

void VROMaterialSubstrateMetal::loadBlinnLighting(const VROMaterial &material) {
    
    /*
     If there's no specular map, then we fall back to Lambert lighting.
     */
    VROMaterialVisual &specular = material.getSpecular();
    if (specular.getTextureType() != VROTextureType::Texture2D) {
        loadLambertLighting(material);
        return;
    }
    
    std::string vertexProgram = "blinn_lighting_vertex";
    std::string fragmentProgram;
    
    VROMaterialVisual &diffuse = material.getDiffuse();
    VROMaterialVisual &reflective = material.getReflective();
    
    if (diffuse.getTextureType() == VROTextureType::None) {
        _textures.push_back(specular.getTexture());

        if (reflective.getTextureType() == VROTextureType::TextureCube) {
            _textures.push_back(reflective.getTexture());
            fragmentProgram = "blinn_lighting_fragment_c_reflect";
        }
        else {
            fragmentProgram = "blinn_lighting_fragment_c";
        }
    }
    else {
        _textures.push_back(diffuse.getTexture());
        _textures.push_back(specular.getTexture());

        if (reflective.getTextureType() == VROTextureType::TextureCube) {
            _textures.push_back(reflective.getTexture());
            fragmentProgram = "blinn_lighting_fragment_t_reflect";
        }
        else {
            fragmentProgram = "blinn_lighting_fragment_t";
        }
    }
    
    _vertexProgramName = vertexProgram;
    _fragmentProgramName = fragmentProgram;
}

void VROMaterialSubstrateMetal::bindMaterialUniforms(float opacity, const VROGeometry &geometry, VRODriver &driver,
                                                     id <MTLRenderCommandEncoder> encoder) {
    // Copied into the command buffer: nodes sharing a material draw it with different
    // opacities in the same frame.
    VROMaterialUniforms values = {};
    VROMaterialUniforms *uniforms = &values;
    VROVector4f diffuse  = _material.getDiffuse().getColor();
    VROVector4f emission = _material.getEmission().getColor();
    if (driver.isLinearRenderingEnabled()) {
        diffuse  = VROMathConvertSRGBToLinearColor(diffuse);
        emission = VROMathConvertSRGBToLinearColor(emission);
    }
    uniforms->diffuse_surface_color = toVectorFloat4(diffuse);
    uniforms->diffuse_intensity = _material.getDiffuse().getIntensity();
    uniforms->shininess = _material.getShininess();
    uniforms->alpha = _material.getTransparency() * opacity;
    uniforms->roughness = _material.getRoughness().getColor().x;
    uniforms->metalness = _material.getMetalness().getColor().x;
    uniforms->ao = _material.getAmbientOcclusion().getColor().x;
    uniforms->tone_mapping_mask = _material.needsToneMapping() ? 1.0f : 0.0f;
    uniforms->bloom_threshold = _material.getBloomThreshold();
    uniforms->post_process_mask = _material.getPostProcessMask() ? 1.0f : 0.0f;
    uniforms->alpha_cutoff =
        _material.getTransparencyMode() == VROTransparencyMode::Mask ? _material.getAlphaCutoff() : 0.0f;
    uniforms->texture_transform = toMatrixFloat4x4(_material.getDiffuse().getContentsTransform());
    uniforms->emissive_color = toVectorFloat3(VROVector3f(emission.x, emission.y, emission.z));
    uniforms->ignores_diffuse_alpha = _material.getIgnoresDiffuseAlpha() ? 1 : 0;
    uniforms->pbr_maps = pbrMaps(_material);
    uniforms->metalness_intensity = _material.getMetalness().getIntensity();
    uniforms->roughness_intensity = _material.getRoughness().getIntensity();
    uniforms->normal_scale = _material.getNormal().getIntensity();
    uniforms->ao_strength = _material.getAmbientOcclusion().getIntensity();
    uniforms->emissive_texture_transform = toMatrixFloat4x4(_material.getEmission().getContentsTransform());

    [encoder setVertexBytes:&values length:sizeof(values) atIndex:2];
    [encoder setFragmentBytes:&values length:sizeof(values) atIndex:2];

    // Bound even without modifiers, because every shader function declares them.
    float modifierUniforms[VROMetalShaderTranslator::kUniformSlots * 4] = {};
    if (_modifierTranslator) {
        _modifierTranslator->writeUniforms(modifierUniforms, &geometry, &_material);
    }
    [encoder setVertexBytes:modifierUniforms length:sizeof(modifierUniforms) atIndex:3];
    [encoder setFragmentBytes:modifierUniforms length:sizeof(modifierUniforms) atIndex:3];
}

void VROMaterialSubstrateMetal::updateSortKey(VROSortKey &key, const std::vector<std::shared_ptr<VROLight>> &lights,
                                              const VRORenderContext &context,
                                              std::shared_ptr<VRODriver> driver) {
    key.shader = _program->getShaderId();
    key.textures = hashTextures(_textures);
}

bool VROMaterialSubstrateMetal::bindShader(int lightsHash,
                                           const std::vector<std::shared_ptr<VROLight>> &lights,
                                           const VRORenderContext &context,
                                           std::shared_ptr<VRODriver> &driver) {
    // The pipeline state is set by the geometry substrate, which knows the target. The lights
    // stay bound for every draw that follows with this material.
    bindLights(lightsHash, lights, context, driver);
    return true;
}

void VROMaterialSubstrateMetal::bindProperties(std::shared_ptr<VRODriver> &driver) {
    // Material uniforms depend on the node's opacity, so VROGeometrySubstrateMetal sets them
    // with each draw, through bindMaterialUniforms.
}

void VROMaterialSubstrateMetal::bindGeometry(float opacity, const VROGeometry &geometry) {
    // In Metal, geometry-specific properties are handled in the geometry substrate
}

void VROMaterialSubstrateMetal::bindView(VROMatrix4f modelMatrix, VROMatrix4f viewMatrix,
                                         VROMatrix4f projectionMatrix, VROMatrix4f normalMatrix,
                                         VROVector3f cameraPosition, VROEyeType eyeType,
                                         const VRORenderContext &context) {
    // In Metal, view uniforms are bound in VROGeometrySubstrateMetal::render
}

void VROMaterialSubstrateMetal::updateTextures() {
    // A visual had its texture swapped. The shaders stay the same unless the texture's
    // type changed, so this is only a new list of textures.
    loadLightingModel(_material);
}

// 1x1 placeholders for the IBL slots, bound whenever the scene has no lighting
// environment. Metal requires every declared fragment texture argument to be bound; the
// shader gates on VROSceneLightingUniforms::has_ibl rather than sampling these.
static id <MTLTexture> getBlankCubeTexture(id <MTLDevice> device) {
    static id <MTLTexture> sBlankCube = nil;
    if (sBlankCube) {
        return sBlankCube;
    }
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
    descriptor.textureType = MTLTextureTypeCube;
    descriptor.pixelFormat = MTLPixelFormatRGBA16Float;
    descriptor.width  = 1;
    descriptor.height = 1;
    descriptor.mipmapLevelCount = 1;
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    sBlankCube = [device newTextureWithDescriptor:descriptor];
    [descriptor release];
    return sBlankCube;
}

static id <MTLTexture> getBlankLUTTexture(id <MTLDevice> device) {
    static id <MTLTexture> sBlankLUT = nil;
    if (sBlankLUT) {
        return sBlankLUT;
    }
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
    descriptor.textureType = MTLTextureType2D;
    descriptor.pixelFormat = MTLPixelFormatRGBA16Float;
    descriptor.width  = 1;
    descriptor.height = 1;
    descriptor.mipmapLevelCount = 1;
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    sBlankLUT = [device newTextureWithDescriptor:descriptor];
    [descriptor release];
    return sBlankLUT;
}

// A 1x1 depth texture array, bound when the scene has no shadow map. Metal requires
// every declared fragment texture argument to be bound, even when the shader never
// samples it.
static id <MTLTexture> getBlankShadowMap(id <MTLDevice> device) {
    static id <MTLTexture> sBlankShadowMap = nil;
    if (sBlankShadowMap) {
        return sBlankShadowMap;
    }
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.pixelFormat = MTLPixelFormatDepth32Float;
    descriptor.width  = 1;
    descriptor.height = 1;
    descriptor.arrayLength = 1;
    descriptor.mipmapLevelCount = 1;
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    sBlankShadowMap = [device newTextureWithDescriptor:descriptor];
    [descriptor release];
    return sBlankShadowMap;
}

void VROMaterialSubstrateMetal::bindLights(int lightsHash,
                                           const std::vector<std::shared_ptr<VROLight>> &lights,
                                           const VRORenderContext &context,
                                           std::shared_ptr<VRODriver> &driver) {

    VRODriverMetal &metal = (VRODriverMetal &)(*driver.get());
    id <MTLRenderCommandEncoder> renderEncoder = metal.getActiveEncoder();

    if (!renderEncoder) {
        return;
    }

    VROSceneLightingUniforms values = {};
    VROSceneLightingUniforms *uniforms = &values;
    VROVector3f ambientLight;
    
    for (const std::shared_ptr<VROLight> &light : lights) {
        // As VROLightingUBO gives them to the GL shaders.
        VROVector3f color = light->getColor();
        if (driver->isLinearRenderingEnabled()) {
            color = VROMathConvertSRGBToLinearColor(color);
        }
        color = color * light->getColorFromTemperature();
        if (light->getType() == VROLightType::Ambient) {
            ambientLight += color.scale(light->getIntensity() / 1000.0);
        }
        else if (uniforms->num_lights < kMaxLights) {
            VROLightUniforms &light_uniforms = uniforms->lights[uniforms->num_lights];
            light_uniforms.type = (int) light->getType();
            light_uniforms.color = toVectorFloat3(color);
            light_uniforms.position = toVectorFloat3(light->getTransformedPosition());
            light_uniforms.direction = toVectorFloat3(light->getTransformedDirection());
            light_uniforms.attenuation_start_distance = light->getAttenuationStartDistance();
            light_uniforms.attenuation_end_distance = light->getAttenuationEndDistance();
            light_uniforms.attenuation_falloff_exp = light->getAttenuationFalloffExponent();
            // cosines of the half angles, as VROLightingUBO gives the GL shaders
            light_uniforms.spot_inner_angle = cos(degrees_to_radians(light->getSpotInnerAngle() * 0.5));
            light_uniforms.spot_outer_angle = cos(degrees_to_radians(light->getSpotOuterAngle() * 0.5));
            light_uniforms.intensity = light->getIntensity();

            // Shadowing. VROShadowPreprocess assigns each shadow-casting light a slice
            // of the shadow map array and leaves the index at -1 otherwise, which is what
            // the shader tests before sampling. The light keeps its index when shadows are
            // turned off, so that alone does not mean that there is a map.
            const bool isShadowed = context.getShadowMap() && _material.getReceivesShadows();
            light_uniforms.shadow_map_index = isShadowed ? light->getShadowMapIndex() : -1;
            light_uniforms.shadow_bias      = light->getShadowBias();
            light_uniforms.shadow_opacity   = light->getShadowOpacity();
            uniforms->shadow_view_matrices[uniforms->num_lights] =
                toMatrixFloat4x4(light->getShadowViewMatrix());
            uniforms->shadow_projection_matrices[uniforms->num_lights] =
                toMatrixFloat4x4(light->getShadowProjectionMatrix());

            uniforms->num_lights++;
        }
    }
    
    uniforms->ambient_light_color = toVectorFloat3(ambientLight);

    // Shadow map at the reserved texture slot 4 (material textures use 0..2). Every
    // lit fragment function declares the argument, and Metal requires a bound texture
    // for each declared argument, so a 1x1 dummy stands in when no light casts a
    // shadow. compute_shadow never samples it: shadow_map_index is -1 in that case.
    {
        id <MTLTexture> shadowTexture = nil;
        std::shared_ptr<VROTexture> shadowMap = context.getShadowMap();
        if (shadowMap) {
            VROTextureSubstrateMetal *substrate =
                (VROTextureSubstrateMetal *) shadowMap->getSubstrate(0, driver, true);
            if (substrate) {
                shadowTexture = substrate->getTexture();
            }
        }
        if (!shadowTexture) {
            shadowTexture = getBlankShadowMap(metal.getDevice());
        }
        [renderEncoder setFragmentTexture:shadowTexture atIndex:4];
    }

    // IBL maps at the reserved slots 5..7. All three are produced together by
    // VROIBLPreprocess, so one flag covers them.
    {
        std::shared_ptr<VROTexture> irradiance = context.getIrradianceMap();
        std::shared_ptr<VROTexture> prefiltered = context.getPrefilteredMap();
        std::shared_ptr<VROTexture> brdf = context.getBRDFMap();
        const bool hasIBL = irradiance && prefiltered && brdf;
        uniforms->has_ibl = hasIBL ? 1 : 0;

        id <MTLTexture> irradianceTexture = nil;
        id <MTLTexture> prefilteredTexture = nil;
        id <MTLTexture> brdfTexture = nil;
        if (hasIBL) {
            VROTextureSubstrateMetal *a = (VROTextureSubstrateMetal *) irradiance->getSubstrate(0, driver, true);
            VROTextureSubstrateMetal *b = (VROTextureSubstrateMetal *) prefiltered->getSubstrate(0, driver, true);
            VROTextureSubstrateMetal *c = (VROTextureSubstrateMetal *) brdf->getSubstrate(0, driver, true);
            if (a) { irradianceTexture = a->getTexture(); }
            if (b) { prefilteredTexture = b->getTexture(); }
            if (c) { brdfTexture = c->getTexture(); }
            if (!irradianceTexture || !prefilteredTexture || !brdfTexture) {
                uniforms->has_ibl = 0;
            }
        }
        if (!irradianceTexture)  { irradianceTexture  = getBlankCubeTexture(metal.getDevice()); }
        if (!prefilteredTexture) { prefilteredTexture = getBlankCubeTexture(metal.getDevice()); }
        if (!brdfTexture)        { brdfTexture        = getBlankLUTTexture(metal.getDevice()); }

        [renderEncoder setFragmentTexture:irradianceTexture  atIndex:5];
        [renderEncoder setFragmentTexture:prefilteredTexture atIndex:6];
        [renderEncoder setFragmentTexture:brdfTexture        atIndex:7];
    }

    // Copied into the command buffer: one material can be drawn under different lights in
    // the same frame.
    [renderEncoder setVertexBytes:&values length:sizeof(values) atIndex:4];
    [renderEncoder setFragmentBytes:&values length:sizeof(values) atIndex:4];
}

uint32_t VROMaterialSubstrateMetal::hashTextures(const std::vector<std::shared_ptr<VROTexture>> &textures) const {
    uint32_t h = 0;
    for (const std::shared_ptr<VROTexture> &texture : textures) {
        h = 31 * h + (texture ? texture->getTextureId() : 0);
    }
    return h;
}

#endif
