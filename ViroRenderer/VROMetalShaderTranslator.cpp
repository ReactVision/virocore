//
//  VROMetalShaderTranslator.cpp
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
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

#include "VROMetalShaderTranslator.h"
#if VRO_METAL

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include "VROLog.h"
#include "VROMaterial.h"
#include "VROShaderModifier.h"
#include "VROStringUtil.h"

// GLSL functions that MSL lacks or defines differently.
static const char *kSupportSource = R"MSL(
template <typename T, typename U>
static T VROMod(T x, U y) {
    return x - y * floor(x / y);   // fmod() keeps the sign of x, GLSL's mod() that of y.
}
template <typename T>
static T VROAtan(T y_over_x) {
    return atan(y_over_x);
}
template <typename T>
static T VROAtan(T y, T x) {
    return atan2(y, x);
}
template <typename T>
static T VRORadians(T degrees) {
    return degrees * 0.017453292519943295f;
}
template <typename T>
static T VRODegrees(T radians) {
    return radians * 57.29577951308232f;
}
template <typename T>
static T VROInverseSqrt(T x) {
    return rsqrt(x);
}
// GLSL compares vectors as a whole, MSL component by component.
static bool VROAll(bool value)  { return value; }
static bool VROAll(bool2 value) { return all(value); }
static bool VROAll(bool3 value) { return all(value); }
static bool VROAll(bool4 value) { return all(value); }
template <typename T, typename U>
static bool VROEqual(T a, U b) {
    return VROAll(a == b);
}
static float4 VROTexture(texture2d<float> source, sampler source_sampler, float2 uv) {
    return source.sample(source_sampler, uv);
}
static float4 VROTexture(texture2d<float> source, sampler source_sampler, float2 uv, float lod_bias) {
    return source.sample(source_sampler, uv, bias(lod_bias));
}
static float4 VROTextureLod(texture2d<float> source, sampler source_sampler, float2 uv, float lod) {
    return source.sample(source_sampler, uv, level(lod));
}
static int2 VROTextureSize(texture2d<float> source, int lod) {
    return int2(source.get_width(lod), source.get_height(lod));
}
)MSL";

const char *VROMetalShaderTranslator::supportSource() {
    return kSupportSource;
}

VROMetalShaderTranslator::VROMetalShaderTranslator(const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers) {
    for (const std::shared_ptr<VROShaderModifier> &modifier : modifiers) {
        addDeclarations(modifier);
    }
}

static bool parseType(const std::string &name, VROShaderProperty *outType, int *outSlots) {
    static const std::map<std::string, std::pair<VROShaderProperty, int>> types = {
        { "bool",  { VROShaderProperty::Bool,  1 } },
        { "int",   { VROShaderProperty::Int,   1 } },
        { "float", { VROShaderProperty::Float, 1 } },
        { "vec2",  { VROShaderProperty::Vec2,  1 } },
        { "vec3",  { VROShaderProperty::Vec3,  1 } },
        { "vec4",  { VROShaderProperty::Vec4,  1 } },
        { "mat4",  { VROShaderProperty::Mat4,  4 } },
    };
    auto it = types.find(name);
    if (it == types.end()) {
        return false;
    }
    *outType  = it->second.first;
    *outSlots = it->second.second;
    return true;
}

void VROMetalShaderTranslator::addDeclarations(const std::shared_ptr<VROShaderModifier> &modifier) {
    std::stringstream lines(modifier->getUniformsSource());
    std::string line;
    while (std::getline(lines, line)) {
        for (char &c : line) {
            if (c == ';' || c == ',') {
                c = ' ';
            }
        }
        std::stringstream words(line);
        std::string word;
        words >> word;
        if (word != "uniform") {
            continue;
        }
        words >> word;
        if (word == "highp" || word == "mediump" || word == "lowp") {
            words >> word;
        }
        const std::string typeName = word;

        // One declaration can name several uniforms.
        while (words >> word) {
            if (typeName == "sampler2D") {
                if (std::find(_samplers.begin(), _samplers.end(), word) == _samplers.end()) {
                    _samplers.push_back(word);
                }
                continue;
            }
            VROShaderProperty type;
            int slots;
            if (!parseType(typeName, &type, &slots)) {
                perr("Shader modifier uniform '%s' has type %s, which the Metal renderer does not support",
                     word.c_str(), typeName.c_str());
                continue;
            }
            bool declared = false;
            for (const Uniform &uniform : _uniforms) {
                declared = declared || uniform.name == word;
            }
            if (declared) {
                continue;
            }
            if (_usedSlots + slots > kUniformSlots) {
                perr("Shader modifier uniform '%s' does not fit in the %d float4s that a material can have",
                     word.c_str(), kUniformSlots);
                continue;
            }
            _uniforms.push_back({ word, type, _usedSlots, modifier });
            _usedSlots += slots;
        }
    }
}

std::string VROMetalShaderTranslator::uniformExpression(const Uniform &uniform, const std::string &block) const {
    auto slot = [&](int offset) {
        return block + ".slots[" + std::to_string(uniform.slot + offset) + "]";
    };
    switch (uniform.type) {
        case VROShaderProperty::Bool: return "(" + slot(0) + ".x != 0.0)";
        case VROShaderProperty::Int:  return "int(" + slot(0) + ".x)";
        case VROShaderProperty::Vec2: return slot(0) + ".xy";
        case VROShaderProperty::Vec3: return slot(0) + ".xyz";
        case VROShaderProperty::Vec4: return slot(0);
        case VROShaderProperty::Mat4:
            return "float4x4(" + slot(0) + ", " + slot(1) + ", " + slot(2) + ", " + slot(3) + ")";
        default:                      return slot(0) + ".x";
    }
}

// The MSL for a GLSL word, or the word itself.
static std::string translateWord(const std::string &word) {
    static const std::map<std::string, std::string> words = {
        { "highp", "" }, { "mediump", "" }, { "lowp", "" },
        { "vec2",  "float2" }, { "vec3",  "float3" }, { "vec4",  "float4" },
        { "ivec2", "int2" },   { "ivec3", "int3" },   { "ivec4", "int4" },
        { "bvec2", "bool2" },  { "bvec3", "bool3" },  { "bvec4", "bool4" },
        { "mat2",  "float2x2" }, { "mat3", "float3x3" }, { "mat4", "float4x4" },
        { "mod",         "VROMod" },
        { "atan",        "VROAtan" },
        { "radians",     "VRORadians" },
        { "degrees",     "VRODegrees" },
        { "inversesqrt", "VROInverseSqrt" },
        { "textureSize", "VROTextureSize" },
        { "dFdx",        "dfdx" },
        { "dFdy",        "dfdy" },
        { "discard",     "discard_fragment()" },
    };
    auto it = words.find(word);
    return it == words.end() ? word : it->second;
}

static bool isWordStart(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static bool isWordPart(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

// The variables that GLSL shaders have at global scope, where the Metal functions keep them.
static const std::map<std::string, std::string> &getStageVariables(VROShaderEntryPoint entryPoint) {
    static const std::map<std::string, std::string> vertex = {
        { "camera_position",   "view.camera_position" },
        { "model_matrix",      "view.model_matrix" },
        { "view_matrix",       "view.view_matrix" },
        { "projection_matrix", "view.projection_matrix" },
        { "normal_matrix",     "view.normal_matrix" },
        { "gl_InstanceID",     "v_instance_id" },
    };
    static const std::map<std::string, std::string> fragment = {
        { "camera_position",    "in.camera_position" },
        { "v_texcoord",         "in.texcoord" },
        { "v_surface_position", "in.surface_position" },
        { "v_color",            "in.color" },
    };
    static const std::map<std::string, std::string> none;
    switch (entryPoint) {
        case VROShaderEntryPoint::Geometry:
        case VROShaderEntryPoint::Vertex:   return vertex;
        case VROShaderEntryPoint::Surface:
        case VROShaderEntryPoint::Fragment: return fragment;
        default:                            return none;
    }
}

static std::string withoutComments(const std::string &source) {
    std::string output;
    size_t i = 0;
    while (i < source.size()) {
        if (source.compare(i, 2, "//") == 0) {
            i = std::min(source.find('\n', i), source.size());
        } else if (source.compare(i, 2, "/*") == 0) {
            const size_t end = source.find("*/", i + 2);
            i = end == std::string::npos ? source.size() : end + 2;
            output += ' ';
        } else {
            output += source[i++];
        }
    }
    return output;
}

// Whether an operand of == or != ends before the character at i: everything that binds less
// tightly does, and so do the ends of the statement and of the enclosing parentheses.
static bool isOperandBoundary(const std::string &source, size_t i) {
    const char c    = source[i];
    const char next = i + 1 < source.size() ? source[i + 1] : 0;
    const char last = i > 0 ? source[i - 1] : 0;
    if (c == '=') {
        return last != '<' && last != '>';
    }
    if (c == '!') {
        return next == '=';
    }
    return strchr(",;{}?:&|^", c) != nullptr;
}

// Rewrites a == b and a != b as calls that also take vectors.
static std::string translateComparisons(std::string source) {
    size_t i = 0;
    while (i + 1 < source.size()) {
        const bool isEqual = source.compare(i, 2, "==") == 0;
        if (!isEqual && source.compare(i, 2, "!=") != 0) {
            i++;
            continue;
        }
        const size_t lineStart = source.rfind('\n', i) == std::string::npos ? 0 : source.rfind('\n', i) + 1;
        const size_t lineText  = source.find_first_not_of(" \t", lineStart);
        if (source[lineText] == '#') {
            i += 2;
            continue;
        }

        size_t start = i;
        for (int depth = 0; start > 0; start--) {
            const char c = source[start - 1];
            if (c == ')' || c == ']') {
                depth++;
            } else if (c == '(' || c == '[') {
                if (depth-- == 0) {
                    break;
                }
            } else if (depth == 0 && isOperandBoundary(source, start - 1)) {
                break;
            }
        }
        start = source.find_first_not_of(" \t\n", start);
        if (source.compare(start, 7, "return ") == 0) {
            start += 7;
        }

        size_t end = i + 2;
        for (int depth = 0; end < source.size(); end++) {
            const char c = source[end];
            if (c == '(' || c == '[') {
                depth++;
            } else if (c == ')' || c == ']') {
                if (depth-- == 0) {
                    break;
                }
            } else if (depth == 0 && isOperandBoundary(source, end)) {
                break;
            }
        }
        const std::string left  = source.substr(start, i - start);
        const std::string right = source.substr(i + 2, end - i - 2);
        source.replace(start, end - start,
                       std::string(isEqual ? "" : "!") + "VROEqual(" + left + ", " + right + ")");
        // The operands can hold comparisons of their own.
        i = start + 1;
    }
    return source;
}

std::string VROMetalShaderTranslator::translate(const std::shared_ptr<VROShaderModifier> &modifier,
                                                const std::string &block) const {
    std::string source = modifier->getBodySource();
    VROStringUtil::replaceAll(source, modifier->getDirective(VROShaderSection::Body), "");
    source = translateComparisons(withoutComments(source));

    std::map<std::string, std::string> variables = getStageVariables(modifier->getEntryPoint());
    for (const Uniform &uniform : _uniforms) {
        variables[uniform.name] = uniformExpression(uniform, block);
    }

    std::string output;
    size_t i = 0;
    while (i < source.size()) {
        // Numbers are copied whole, so the "e" of 1e3 is not taken for a word.
        if (isdigit((unsigned char)source[i])) {
            while (i < source.size() && (isWordPart(source[i]) || source[i] == '.')) {
                output += source[i++];
            }
            continue;
        }
        if (!isWordStart(source[i])) {
            output += source[i++];
            continue;
        }
        const bool isMember = !output.empty() && output.back() == '.';
        std::string word;
        while (i < source.size() && isWordPart(source[i])) {
            word += source[i++];
        }
        if (isMember) {
            output += word;
            continue;
        }
        if (word == "texture" || word == "textureLod") {
            // texture(name, uv) also needs the sampler that goes with the texture.
            const size_t open  = source.find_first_not_of(" \t", i);
            const size_t start = open == std::string::npos ? open : source.find_first_not_of(" \t\n", open + 1);
            if (start != std::string::npos && source[open] == '(' && isWordStart(source[start])) {
                size_t end = start;
                while (end < source.size() && isWordPart(source[end])) {
                    end++;
                }
                const std::string name = source.substr(start, end - start);
                output += (word == "texture" ? "VROTexture(" : "VROTextureLod(") + name + ", " + name + "_sampler";
                i = end;
                continue;
            }
        }
        auto variable = variables.find(word);
        output += variable != variables.end() ? variable->second : translateWord(word);
    }
    return output;
}

// Receives the value that a uniform binder sets.
class VROMetalUniformValue : public VROUniform {
public:
    VROMetalUniformValue(const std::string &name, VROShaderProperty type, float *output) :
        VROUniform(name), _type(type), _output(output) {
        setLocation(0);
    }
    void set(const void *value) override {
        switch (_type) {
            case VROShaderProperty::Bool:
            case VROShaderProperty::Int:  _output[0] = (float)*(const int *)value;             break;
            case VROShaderProperty::Vec2: memcpy(_output, value, 2 * sizeof(float));           break;
            case VROShaderProperty::Vec3: memcpy(_output, value, 3 * sizeof(float));           break;
            case VROShaderProperty::Vec4: memcpy(_output, value, 4 * sizeof(float));           break;
            case VROShaderProperty::Mat4: memcpy(_output, value, 16 * sizeof(float));          break;
            default:                      _output[0] = *(const float *)value;                  break;
        }
    }

private:
    const VROShaderProperty _type;
    float *_output;
};

template <typename T>
static const T *findValue(const std::map<std::string, T> &values, const std::string &name) {
    auto it = values.find(name);
    return it == values.end() ? nullptr : &it->second;
}

static void writeMaterialValue(float *output, const std::string &name, VROShaderProperty type,
                               const VROMaterial &material) {
    if (type == VROShaderProperty::Vec2) {
        if (const VROVector2f *value = findValue(material.getShaderUniformVec2s(), name)) {
            output[0] = value->x; output[1] = value->y;
        }
    } else if (type == VROShaderProperty::Vec3) {
        if (const VROVector3f *value = findValue(material.getShaderUniformVec3s(), name)) {
            output[0] = value->x; output[1] = value->y; output[2] = value->z;
        }
    } else if (type == VROShaderProperty::Vec4) {
        if (const VROVector4f *value = findValue(material.getShaderUniformVec4s(), name)) {
            output[0] = value->x; output[1] = value->y; output[2] = value->z; output[3] = value->w;
        }
    } else if (type == VROShaderProperty::Mat4) {
        if (const VROMatrix4f *value = findValue(material.getShaderUniformMat4s(), name)) {
            memcpy(output, value->getArray(), 16 * sizeof(float));
        }
    } else if (const float *value = findValue(material.getShaderUniformFloats(), name)) {
        output[0] = *value;
    }
}

void VROMetalShaderTranslator::writeUniforms(float *slots, const VROGeometry *geometry,
                                             const VROMaterial *material) const {
    memset(slots, 0, kUniformSlots * 4 * sizeof(float));
    for (const Uniform &uniform : _uniforms) {
        float *output = slots + uniform.slot * 4;
        VROUniformBinder *binder = uniform.modifier->getUniformBinder(uniform.name);
        if (binder) {
            VROMetalUniformValue value(uniform.name, uniform.type, output);
            binder->setForMaterial(&value, geometry, material);
        } else if (material) {
            writeMaterialValue(output, uniform.name, uniform.type, *material);
        }
    }
}

#endif  // VRO_METAL
