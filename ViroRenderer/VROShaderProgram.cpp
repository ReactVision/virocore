//
//  VROShaderProgram.cpp
//  ViroRenderer
//
//  Created by Raj Advani on 4/22/16.
//  Copyright © 2016 Viro Media. All rights reserved.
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

#include "VROShaderProgram.h"
#include "VROLog.h"
#include "VROVector3f.h"
#include "VROVector4f.h"
#include "VROMatrix4f.h"
#include "VROGeometrySource.h"
#include "VROShaderModifier.h"
#include "VROPlatformUtil.h"
#include "VROGeometryUtil.h"
#include "VROAllocationTracker.h"
#include "VROBoneUBO.h"
#include "VROStringUtil.h"
#include "VRODriverOpenGL.h"
#include <atomic>
#include <set>
#include <sstream>

#define kDebugShaders 0

static std::atomic_int sMaterialId;
static const int shaderMaxLogLength = 4096;
char shaderLog[shaderMaxLogLength];

std::string loadTextAsset(std::string resource) {
    return VROPlatformLoadResourceAsString(resource, "glsl");
}

/////////////////////////////////////////////////////////////////////////////////
//
//  Initialization
//
/////////////////////////////////////////////////////////////////////////////////
#pragma mark -
#pragma mark Initialization

VROShaderProgram::VROShaderProgram(std::string vertexShader, std::string fragmentShader,
                                   const std::vector<std::string> &samplers,
                                   const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers,
                                   int attributes,
                                   std::shared_ptr<VRODriverOpenGL> driver) :
    _shaderId(sMaterialId++),
    _lightingFragmentBlockIndex(GL_INVALID_INDEX),
    _lightingVertexBlockIndex(GL_INVALID_INDEX),
    _bonesBlockIndex(GL_INVALID_INDEX),
    _particlesVertexBlockIndex(GL_INVALID_INDEX),
    _particlesFragmentBlockIndex(GL_INVALID_INDEX),
    _attributes(attributes),
    _uniformsNeedRebind(true),
    _shaderName(fragmentShader),
    _program(0),
    _failedToLink(false),
    _failedToCompile(false),
    _samplers(samplers),
    _driver(driver) {
    
    if (VROStringUtil::endsWith(fragmentShader, "_fsh")) {
        _shaderName = fragmentShader.substr(0, fragmentShader.length() - 4);
    }
    _vertexSource = loadTextAsset(vertexShader);
    _fragmentSource = loadTextAsset(fragmentShader);

    // Inflate includes after modifiers (for cases where modifiers have includes)
    inflateVertexShaderModifiers(modifiers, _vertexSource);
    inflateIncludes(_vertexSource);

    inflateFragmentShaderModifiers(modifiers, _fragmentSource);
    inflateIncludes(_fragmentSource);
       
    std::string vertexAssignments = "_geometry.position = position;\n";
    if ((_attributes & (int)VROShaderMask::Tex) != 0) {
        vertexAssignments += "_geometry.texcoord = texcoord;\n";
    }
    if ((_attributes & (int)VROShaderMask::Color) != 0) {
        // No assignment: the vertex shader passes color straight to the v_color
        // varying, so it never travels through _geometry.
    }
    if ((_attributes & (int)VROShaderMask::Norm) != 0) {
        vertexAssignments += "_geometry.normal = normal;\n";
    }
    if ((_attributes & (int)VROShaderMask::Tangent) != 0) {
        vertexAssignments += "_geometry.tangent = tangent;\n";
    }
    if ((_attributes & (int)VROShaderMask::BoneIndex) != 0) {
        vertexAssignments += "_geometry.bone_indices = ivec4(bone_indices);\n";
    }
    if ((_attributes & (int)VROShaderMask::BoneWeight) != 0) {
        vertexAssignments += "_geometry.bone_weights = bone_weights;\n";
    }
    inject("#inject vertex_assignments", vertexAssignments, _vertexSource);
        
    if (driver->getGPUType() == VROGPUType::Adreno330OrOlder) {
        std::map<std::string, std::string> adrenoReplacements;
        adrenoReplacements["_surface."] = "_surface_";
        adrenoReplacements["_vertex."] = "_vertex_";
        adrenoReplacements["_geometry."] = "_geometry_";
        adrenoReplacements["_transforms."] = "_transforms_";
        
        for (auto kv : adrenoReplacements) {
            VROStringUtil::replaceAll(_vertexSource, kv.first, kv.second);
            VROStringUtil::replaceAll(_fragmentSource, kv.first, kv.second);
        }
        pinfo("Inflated Adreno 330 replacements for shader source");
    }
    
    passert (!_vertexSource.empty() && !_fragmentSource.empty());
        
    _modifiers = modifiers;
    addStandardUniforms();
    addModifierUniforms();
        
    ALLOCATION_TRACKER_ADD(Shaders, 1);
}

/////////////////////////////////////////////////////////////////////////////////
//
//  Destruction
//
/////////////////////////////////////////////////////////////////////////////////
#pragma mark -
#pragma mark Destruction

VROShaderProgram::~VROShaderProgram() {
    for (VROUniform *uniform : _uniforms) {
        delete (uniform);
    }

    // Ensure we are deleting GL objects with the current GL context
    std::shared_ptr<VRODriverOpenGL> driver = _driver.lock();
    if (driver) {
        driver->deleteProgram(_program);
    }
    
    ALLOCATION_TRACKER_SUB(Shaders, 1);
}

/////////////////////////////////////////////////////////////////////////////////
//
//  Compiling and Linking
//
/////////////////////////////////////////////////////////////////////////////////
#pragma mark -
#pragma mark Compiling and Linking

bool VROShaderProgram::hydrate() {
    // A compile failure is in the source, not the driver: compiling it again every frame would fail
    // the same way, so it is not retried (link failures are, see below).
    if (_failedToCompile) {
        return false;
    }
    passert (_program == 0);

#if kDebugShaders
    if (!_shaderName.empty()) {
        pinfo("Compiling shader [%s]", _shaderName.c_str());
    }
    else {
        pinfo("Compiling anonymous shader");
    }
#endif

    // If compiling and linking fails, we set this to true so that the renderer will try again
    // later. Note we only retry because of driver bugs: specifically, the Adreno 530 fails
    // to link with multiple render targets something around 50% of the time. Retrying fixes
    // the issue.
    if (!compileAndLink()) {
        _failedToLink = true;
        return false;
    } else {
        _failedToLink = false;
    }
    return true;
}

bool VROShaderProgram::isHydrated() const {
    return _program != 0 && !_failedToLink;
}

void VROShaderProgram::evict() {
    if (_program != 0) {
        std::shared_ptr<VRODriverOpenGL> driver = _driver.lock();
        if (driver) {
            driver->deleteProgram(_program);
        }
    }

    _uniformsNeedRebind = true;
    for (VROUniform *uniform : _uniforms) {
        uniform->reset();
    };
    _program = 0;
}

bool VROShaderProgram::compileShader(GLuint *shader, GLenum type, const char *source) {
    GLint status;
    int len = (int) strlen(source);

    *shader = GL( glCreateShader(type) );
    GL( glShaderSource(*shader, 1, &source, &len) );
    GL( glCompileShader(*shader) );

    GL( glGetShaderiv(*shader, GL_COMPILE_STATUS, &status) );
    if (status == 0) {
        GLint logLength;
        GL( glGetShaderInfoLog(*shader, shaderMaxLogLength, &logLength, shaderLog) );
        if (logLength > 1) { // when there are no logs we have just a '\n', don't print that out
            perr("Shader compile log:\n%s", shaderLog);
        }

        GL( glDeleteShader(*shader) );
        return false;
    }

    return true;
}

bool VROShaderProgram::linkProgram(GLuint prog) {
    GLint status;
    GL( glLinkProgram(prog) );

    GL( glGetProgramiv(prog, GL_LINK_STATUS, &status) );
    if (status == 0) {
        GLint logLength;
        GL( glGetProgramInfoLog(prog, shaderMaxLogLength, &logLength, shaderLog) );
        if (logLength > 1) {
            perr("Program link log:\n%s", shaderLog);
        }
        return false;
    }

    return true;
}

bool VROShaderProgram::validateProgram(GLuint prog) {
    GLint status;
    GL( glValidateProgram(prog) );

#if kDebugShaders
    GLint logLength;
    GL( glGetProgramInfoLog(prog, shaderMaxLogLength, &logLength, shaderLog) );
    if (logLength > 1) {
        perr("Program validate log:\n%s", shaderLog);
    }
#endif

    GL( glGetProgramiv(prog, GL_VALIDATE_STATUS, &status) );
    if (status == 0) {
        return false;
    }
    return true;
}

bool VROShaderProgram::compileAndLink() {
    GLuint vertShader, fragShader;
    _program = GL( glCreateProgram() );

    if (_program == 0) {
        if (_shaderName.empty()) {
            pinfo("Could not create shader program with glCreateProgram for anonymous shader (do you have an active EGL context?)");
        } else {
            pinfo("Could not create shader program with glCreateProgram for shader with name[%s] (do you have an active EGL context?)", _shaderName.c_str());
        }

        // Return true here so we retry the compile later
        return true;
    }

#if kDebugShaders
    if (!_shaderName.empty()) {
        pinfo("Compiling and linking shader with name %s into GL object %d", _shaderName.c_str(), _program);
    }
    else {
        pinfo("Compiling and linking anonymous shader into GL object %d", _program);
    }
#endif

    /*
     Compile and attach the shaders to the program.
     */
    passert (!_vertexSource.empty());
    passert (!_fragmentSource.empty());

    if (!compileShader(&vertShader, GL_VERTEX_SHADER, _vertexSource.c_str())) {
        pwarn("Failed to compile vertex shader \"%s\" with code:\n",
               _shaderName.c_str());
        VROStringUtil::printCode(_vertexSource);
#if VRO_PLATFORM_WASM
        // On the web a bad shader modifier must not take the page down: the program is dropped and
        // the elements using it are skipped.
        perr("Failed to compile vertex shader %s; elements using it will not be drawn", _shaderName.c_str());
        GL( glDeleteProgram(_program) );
        _program = 0;
        _failedToCompile = true;
#else
        pabort("Failed to compile vertex shader %s", _shaderName.c_str());
#endif
        return false;
    }

    if (!compileShader(&fragShader, GL_FRAGMENT_SHADER, _fragmentSource.c_str())) {
        pwarn("Failed to compile fragment shader \"%s\" with code:\n",
               _shaderName.c_str());
        VROStringUtil::printCode(_fragmentSource);
#if VRO_PLATFORM_WASM
        perr("Failed to compile fragment shader %s; elements using it will not be drawn", _shaderName.c_str());
        GL( glDeleteShader(vertShader) );
        GL( glDeleteProgram(_program) );
        _program = 0;
        _failedToCompile = true;
#else
        pabort("Failed to compile fragment shader %s", _shaderName.c_str());
#endif
        return false;
    }

    GL( glAttachShader(_program, vertShader) );
    GL( glAttachShader(_program, fragShader) );

    /*
     Bind attribute locations.
     */
    bindAttributes();

    /*
     Link the program.
     */
    if (!linkProgram(_program)) {
        pinfo("Failed to link program %d, name %s", _program, _shaderName.c_str());
        if (vertShader) {
            GL( glDeleteShader(vertShader) );
            vertShader = 0;
        }
        if (fragShader) {
            GL( glDeleteShader(fragShader) );
            fragShader = 0;
        }
        if (_program) {
            GL( glDeleteProgram(_program) );
            _program = 0;
        }
        
        return false;
    }

    /*
     Release vertex and fragment shaders.
     */
    if (vertShader) {
        GL( glDeleteShader(vertShader) );
    }
    if (fragShader) {
        GL( glDeleteShader(fragShader) );
    }

#if kDebugShaders
    pinfo("Finished compiling shader %s", _shaderName.c_str());
#endif

    return true;
}

bool VROShaderProgram::bind() {
    if (_failedToLink) {
        return false;
    }

    passert (isHydrated());
    GL( glUseProgram(_program) );

    // Bind uniform locations here, if required.
    if (_uniformsNeedRebind) {
        bindUniformBlocks();
        findUniformLocations();
        _uniformsNeedRebind = false;
    }

    return true;
}

void VROShaderProgram::unbind() {
    GL( glUseProgram(0) );
}

/////////////////////////////////////////////////////////////////////////////////
//
//  Uniforms
//
/////////////////////////////////////////////////////////////////////////////////
#pragma mark -
#pragma mark Uniforms

VROUniform *VROShaderProgram::addUniform(VROShaderProperty type, int arraySize, const std::string &name) {
    VROUniform *uniform = VROUniform::newUniformForType(name, type, arraySize);
    _uniforms.push_back(uniform);
    _uniformsNeedRebind = true;
    
    return uniform;
}

VROUniform *VROShaderProgram::getUniform(const std::string &name) {
    for (VROUniform *uniform : _uniforms) {
        if (uniform->getName() == name) {
            return uniform;
        }
    }
    return nullptr;
}

void VROShaderProgram::findUniformLocations() {
    for (VROUniform *uniform : _uniforms) {
        int location = GL( glGetUniformLocation(_program, uniform->getName().c_str()) );
        uniform->setLocation(location);
    };
    
    int samplerIdx = 0;
    for (std::string &samplerName : _samplers) {
        int location = GL( glGetUniformLocation(_program, samplerName.c_str()) );
        GL( glUniform1i(location, samplerIdx) );

        ++samplerIdx;
    }

    // Assign texture units to modifier-declared samplers, continuing from where _samplers left off.
    for (const std::string &samplerName : _modifierSamplers) {
        int location = GL( glGetUniformLocation(_program, samplerName.c_str()) );
        GL( glUniform1i(location, samplerIdx) );
        ++samplerIdx;
    }
}

void VROShaderProgram::addModifierUniforms() {
    for (const std::shared_ptr<VROShaderModifier> &modifier : _modifiers) {
        std::vector<std::string> uniformNames = modifier->getUniforms();

        for (std::string &uniformName : uniformNames) {
            VROUniformBinder *binder = modifier->getUniformBinder(uniformName);
            if (binder != nullptr) {
                 VROUniform *uniform = VROUniform::newUniformForType(binder->getName(), binder->getType(), 1);
                _uniforms.push_back(uniform);
            }
        }

        // Parse custom shader uniforms from the uniform declarations
        std::string uniformsSource = modifier->getUniformsSource();
        parseCustomUniforms(uniformsSource);
    }
}

void VROShaderProgram::parseCustomUniforms(const std::string &uniformsSource) {
    // Parse uniform declarations like "uniform highp float time;"
    std::istringstream stream(uniformsSource);
    std::string line;

    while (std::getline(stream, line)) {
        // Trim whitespace
        size_t start = line.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) continue;
        line = line.substr(start);

        // Check if it's a uniform declaration
        if (!VROStringUtil::startsWith(line, "uniform ")) {
            continue;
        }

        // Parse: "uniform highp float time;" or "uniform sampler2D tex;"
        // Format: uniform [precision] type name;
        std::istringstream lineStream(line);
        std::string token, precision, type, name;

        lineStream >> token; // "uniform"
        lineStream >> precision; // might be precision qualifier or type
        lineStream >> type; // might be name if no precision

        // If we got 3 tokens, precision is actually the type
        if (type.empty() || type == ";") {
            type = precision;
            precision = "";
        } else {
            lineStream >> name;
        }

        // If name is empty, this was a 3-token declaration: "uniform <type> <name>;"
        // e.g. "uniform mat4 camera_image_transform;" parsed as precision="mat4", type="name;"
        // In this case precision IS the real type, and type IS the name.
        if (name.empty()) {
            name = type;   // type slot holds the name
            type = precision; // precision slot holds the real GLSL type
            precision = "";
        }

        // Clean up name (remove semicolon)
        size_t semicolon = name.find(';');
        if (semicolon != std::string::npos) {
            name = name.substr(0, semicolon);
        }

        if (name.empty() || type.empty()) {
            continue;
        }

        // Collect modifier-declared samplers so they can be assigned texture units.
        // They are NOT added to _uniforms (GL handles them via glUniform1i like _samplers).
        // Check both `type` and `precision` because the parser may place the sampler type in
        // either slot depending on whether a precision qualifier is present:
        //   "uniform highp sampler2D x;" → type="sampler2D"
        //   "uniform sampler2D x;"       → precision="sampler2D", type="x;"
        if (VROStringUtil::startsWith(type, "sampler") || VROStringUtil::startsWith(precision, "sampler")) {
            // Skip if already in the standard sampler list (_samplers); it is handled there
            // and adding it again to _modifierSamplers would cause double texture-unit assignment
            // and a null dereference in loadTextures / hashTextures.
            bool isStandardSampler = false;
            for (const std::string &s : _samplers) {
                if (s == name) { isStandardSampler = true; break; }
            }
            if (isStandardSampler) {
                continue;
            }
            bool samplerExists = false;
            for (const std::string &existing : _modifierSamplers) {
                if (existing == name) { samplerExists = true; break; }
            }
            if (!samplerExists) {
                _modifierSamplers.push_back(name);
            }
            continue;
        }

        // Check if this uniform already exists (from binders)
        bool exists = false;
        for (VROUniform *uniform : _uniforms) {
            if (uniform->getName() == name) {
                exists = true;
                break;
            }
        }
        if (exists) {
            continue;
        }

        // Determine type
        VROShaderProperty shaderType;
        if (type == "float") {
            shaderType = VROShaderProperty::Float;
        } else if (type == "vec2") {
            shaderType = VROShaderProperty::Vec2;
        } else if (type == "vec3") {
            shaderType = VROShaderProperty::Vec3;
        } else if (type == "vec4") {
            shaderType = VROShaderProperty::Vec4;
        } else if (type == "int") {
            shaderType = VROShaderProperty::Int;
        } else if (type == "mat4") {
            shaderType = VROShaderProperty::Mat4;
        } else if (type == "mat3") {
            shaderType = VROShaderProperty::Mat3;
        } else if (type == "mat2") {
            shaderType = VROShaderProperty::Mat2;
        } else {
            // Unknown type, skip
            continue;
        }

        VROUniform *uniform = VROUniform::newUniformForType(name, shaderType, 1);
        _uniforms.push_back(uniform);
    }
}

#pragma mark - Standard 3D Shader

void VROShaderProgram::bindAttributes() {
    GL( glBindAttribLocation(_program, (int)VROGeometrySourceSemantic::Vertex, "position") );
    
    if ((_attributes & (int)VROShaderMask::Tex) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Texcoord), "texcoord") );
    }
    if ((_attributes & (int)VROShaderMask::Tex1) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Texcoord1), "texcoord1") );
    }
    if ((_attributes & (int)VROShaderMask::Color) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Color), "color") );
    }
    if ((_attributes & (int)VROShaderMask::Norm) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Normal), "normal") );
    }
    if ((_attributes & (int)VROShaderMask::Tangent) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Tangent), "tangent") );
    }
    if ((_attributes & (int)VROShaderMask::BoneIndex) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::BoneIndices), "bone_indices") );
    }
    if ((_attributes & (int)VROShaderMask::BoneWeight) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::BoneWeights), "bone_weights") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_0) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_0), "morph_0") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_1) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_1), "morph_1") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_2) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_2), "morph_2") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_3) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_3), "morph_3") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_4) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_4), "morph_4") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_5) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_5), "morph_5") );
    }
    if ((_attributes & (int)VROShaderMask::Morph_6) != 0) {
        GL( glBindAttribLocation(_program, VROGeometryUtilParseAttributeIndex(VROGeometrySourceSemantic::Morph_6), "morph_6") );
    }
}

void VROShaderProgram::bindUniformBlocks() {
    // The calls to glUniformBlockBinding link the shader's block index to the binding point.
    // Within each Viro UBO class we use glBindBuffer base to then link the actual UBO data
    // the same binding point.

    _lightingFragmentBlockIndex = GL( glGetUniformBlockIndex(_program, "lighting_fragment") );
    if (_lightingFragmentBlockIndex != GL_INVALID_INDEX) {
        GL( glUniformBlockBinding(_program, _lightingFragmentBlockIndex, sLightingFragmentUBOBindingPoint) );
    }
    _lightingVertexBlockIndex = GL( glGetUniformBlockIndex(_program, "lighting_vertex") );
    if (_lightingVertexBlockIndex != GL_INVALID_INDEX) {
        GL( glUniformBlockBinding(_program, _lightingVertexBlockIndex, sLightingVertexUBOBindingPoint) );
    }
    
    _bonesBlockIndex = GL( glGetUniformBlockIndex(_program, kDualQuaternionEnabled ? "bones_dq" : "bones") );
    if (_bonesBlockIndex != GL_INVALID_INDEX) {
        GL( glUniformBlockBinding(_program, _bonesBlockIndex, sBonesUBOBindingPoint) );
    }
    
    _particlesVertexBlockIndex = GL( glGetUniformBlockIndex(_program, "particles_vertex_data") );
    if (_particlesVertexBlockIndex != GL_INVALID_INDEX) {
        GL( glUniformBlockBinding(_program, _particlesVertexBlockIndex, sParticleVertexUBOBindingPoint) );
    }
    _particlesFragmentBlockIndex = GL( glGetUniformBlockIndex(_program, "particles_fragment_data") );
    if (_particlesFragmentBlockIndex != GL_INVALID_INDEX) {
        GL( glUniformBlockBinding(_program, _particlesFragmentBlockIndex, sParticleFragmentUBOBindingPoint) );
    }
}

void VROShaderProgram::addStandardUniforms() {
    addUniform(VROShaderProperty::Mat4, 1, "normal_matrix");
    addUniform(VROShaderProperty::Mat4, 1, "model_matrix");
    addUniform(VROShaderProperty::Mat4, 1, "view_matrix");
    addUniform(VROShaderProperty::Mat4, 1, "projection_matrix");
    addUniform(VROShaderProperty::Vec3, 1, "camera_position");
    addUniform(VROShaderProperty::Float, 1, "eye_type");

    addUniform(VROShaderProperty::Vec4, 1, "material_diffuse_surface_color");
    addUniform(VROShaderProperty::Float, 1, "material_diffuse_intensity");
    addUniform(VROShaderProperty::Float, 1, "material_alpha");
    addUniform(VROShaderProperty::Float, 1, "material_shininess");

    addUniform(VROShaderProperty::Float, 1, "material_roughness");
    addUniform(VROShaderProperty::Float, 1, "material_roughness_intensity");
    addUniform(VROShaderProperty::Float, 1, "material_metalness");
    addUniform(VROShaderProperty::Float, 1, "material_metalness_intensity");
    addUniform(VROShaderProperty::Float, 1, "material_ao");
    addUniform(VROShaderProperty::Float, 1, "material_alpha_cutoff");
    addUniform(VROShaderProperty::Vec3, 1, "material_emissive_color");

    // AR Occlusion uniforms (used by occlusion mask modifier for depth-based occlusion)
    addUniform(VROShaderProperty::Vec3, 1, "ar_camera_position");
    addUniform(VROShaderProperty::Vec3, 1, "ar_viewport_size");
    addUniform(VROShaderProperty::Mat4, 1, "ar_depth_texture_transform");
    addUniform(VROShaderProperty::Float, 1, "ar_depth_is_monocular");

    // AR Semantic uniforms (used by semantic mask modifier, independent of depth occlusion)
    addUniform(VROShaderProperty::Mat4, 1, "ar_semantic_texture_transform");
}

#pragma mark - Source Inflation and Shader Modifiers

const std::string &VROShaderProgram::getVertexSource() const {
    return _vertexSource;
}

const std::string &VROShaderProgram::getFragmentSource() const {
    return _fragmentSource;
}

void VROShaderProgram::inflateIncludes(std::string &source) const {
    std::string includeDirective("#include ");
    
    size_t includeStart = source.find(includeDirective);
    if (includeStart == std::string::npos) {
        return;
    }
    
    size_t includeEnd = source.find("\n", includeStart);
    std::string includeFile = source.substr(includeStart + includeDirective.size(),
                                            includeEnd - (includeStart + includeDirective.size()));
    
    std::string includeSource = loadTextAsset(includeFile.c_str());
    source.replace(includeStart, includeEnd - includeStart, includeSource);
    
    // Support recursive includes by invoking this again with the result
    inflateIncludes(source);
}

void VROShaderProgram::inject(const std::string &directive, const std::string &code, std::string &source) const {
    size_t directiveStart = source.find(directive);
    if (directiveStart == std::string::npos) {
        return;
    }
    size_t directiveEnd = source.find("\n", directiveStart);
    source.replace(directiveStart, directiveEnd - directiveStart, code);
}

void VROShaderProgram::inflateVertexShaderModifiers(const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers,
                                                    std::string &source) {
    std::vector<std::shared_ptr<VROShaderModifier>> sorted(modifiers);
    std::stable_sort(sorted.begin(), sorted.end(), [](const std::shared_ptr<VROShaderModifier> &a,
                                                      const std::shared_ptr<VROShaderModifier> &b) {
        return a->getPriority() < b->getPriority();
    });

    // Collect unique varying declarations from all modifiers and inject as 'out' in the vertex shader.
    {
        std::set<std::string> seen;
        std::string varyingDecls;
        for (const std::shared_ptr<VROShaderModifier> &modifier : sorted) {
            for (const std::string &varying : modifier->getVaryings()) {
                if (seen.insert(varying).second) {
                    varyingDecls += "out " + varying + ";\n";
                }
            }
        }
        if (!varyingDecls.empty()) {
            insertModifier(varyingDecls, "#pragma varying_out_declarations", source);
        }
    }

    for (const std::shared_ptr<VROShaderModifier> &modifier : sorted) {
        if (modifier->getEntryPoint() != VROShaderEntryPoint::Geometry &&
            modifier->getEntryPoint() != VROShaderEntryPoint::Vertex) {
            continue;
        }

        insertModifier(modifier->getBodySource(), modifier->getDirective(VROShaderSection::Body), source);
        insertModifier(modifier->getUniformsSource(), modifier->getDirective(VROShaderSection::Uniforms), source);
        inflateReplacements(modifier->getReplacements(), source);

        if (!modifier->getName().empty()) {
            _shaderName.append("_").append(modifier->getName());
        }
    }
}

void VROShaderProgram::inflateFragmentShaderModifiers(const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers,
                                                      std::string &source) {
    std::vector<std::shared_ptr<VROShaderModifier>> sorted(modifiers);
    std::stable_sort(sorted.begin(), sorted.end(), [](const std::shared_ptr<VROShaderModifier> &a,
                                                      const std::shared_ptr<VROShaderModifier> &b) {
        return a->getPriority() < b->getPriority();
    });

    // Collect unique varying declarations from all modifiers and inject as 'in' in the fragment shader.
    {
        std::set<std::string> seen;
        std::string varyingDecls;
        for (const std::shared_ptr<VROShaderModifier> &modifier : sorted) {
            for (const std::string &varying : modifier->getVaryings()) {
                if (seen.insert(varying).second) {
                    varyingDecls += "in " + varying + ";\n";
                }
            }
        }
        if (!varyingDecls.empty()) {
            insertModifier(varyingDecls, "#pragma varying_in_declarations", source);
        }
    }

    for (const std::shared_ptr<VROShaderModifier> &modifier : sorted) {
        if (modifier->getEntryPoint() != VROShaderEntryPoint::Surface &&
            modifier->getEntryPoint() != VROShaderEntryPoint::LightingModel &&
            modifier->getEntryPoint() != VROShaderEntryPoint::Fragment &&
            modifier->getEntryPoint() != VROShaderEntryPoint::Image) {
            continue;
        }

        insertModifier(modifier->getBodySource(), modifier->getDirective(VROShaderSection::Body), source);
        insertModifier(modifier->getUniformsSource(), modifier->getDirective(VROShaderSection::Uniforms), source);
        inflateReplacements(modifier->getReplacements(), source);

        if (!modifier->getName().empty()) {
            _shaderName.append("_").append(modifier->getName());
        }
    }

#ifdef VRO_PLATFORM_ANDROID
    // On Android, camera_texture is an OES external image texture.
    // When any modifier uses it, inject the required extension directive and
    // replace 'sampler2D camera_texture' with 'samplerExternalOES camera_texture'
    // so users can write platform-agnostic 'uniform sampler2D camera_texture' declarations.
    {
        bool needsOES = false;
        for (const auto &modifier : sorted) {
            if (modifier->requiresCameraTexture()) {
                needsOES = true;
                break;
            }
        }
        if (needsOES) {
            // Runtime check: VRO_PLATFORM_ANDROID is also defined as 1 for plain .cpp
            // compilation units on iOS (VRODefines.h gates on __OBJC__). Query the GL
            // extension string at runtime — on iOS it won't contain GL_OES_EGL_image_external
            // so the injection is safely skipped.
            const char *glExts = (const char *)glGetString(GL_EXTENSIONS);
            const bool hasBaseOES = glExts && (strstr(glExts, "GL_OES_EGL_image_external") != nullptr);
            if (hasBaseOES) {
                // GLSL ES 3.0+ (#version 300 es / 310 es / 320 es) should use the _essl3 variant
                // when available. Some drivers only expose the base extension (without _essl3);
                // injecting the _essl3 name on such a driver causes "extension not supported"
                // compile errors. Check the extension string explicitly and fall back to the
                // base directive when the _essl3 variant is not listed.
                const bool isESSL3 = source.find("#version 3") != std::string::npos;
                std::string oesExt;
                if (isESSL3) {
                    const bool hasESSL3OES = strstr(glExts, "GL_OES_EGL_image_external_essl3") != nullptr;
                    oesExt = hasESSL3OES
                        ? "#extension GL_OES_EGL_image_external_essl3 : require\n"
                        : "#extension GL_OES_EGL_image_external : require\n";
                } else {
                    oesExt = "#extension GL_OES_EGL_image_external : require\n";
                }
                size_t versionEnd = source.find('\n');
                if (versionEnd != std::string::npos) {
                    source.insert(versionEnd + 1, oesExt);
                } else {
                    source = oesExt + source;
                }
                VROStringUtil::replaceAll(source, "sampler2D camera_texture", "samplerExternalOES camera_texture");
            }
        }
    }
#endif
}

void VROShaderProgram::inflateReplacements(const std::map<std::string, std::string> &replacements, std::string &source) const {
    for (auto key : replacements) {
        const std::string &stringMatching = key.first;
        const std::string &replacementString = key.second;
        
        size_t replaceStart = source.find(stringMatching);
        if (replaceStart != std::string::npos) {
            size_t replaceEnd = source.find("\n", replaceStart);
            source.replace(replaceStart, replaceEnd - replaceStart, replacementString);
        }
    }
}

void VROShaderProgram::insertModifier(std::string modifierSource, std::string directive,
                                      std::string &source) const {

    size_t start = source.find(directive);
    if (start == std::string::npos) {
        return;
    }
    
    size_t end = source.find("\n", start);
    source.replace(start, end - start + 1, modifierSource);
}
