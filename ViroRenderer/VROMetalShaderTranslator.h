//
//  VROMetalShaderTranslator.h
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

#ifndef VROMetalShaderTranslator_h
#define VROMetalShaderTranslator_h

#include "VRODefines.h"
#if VRO_METAL

#include <map>
#include <memory>
#include <string>
#include <vector>
#include "VROUniform.h"

class VROGeometry;
class VROMaterial;
class VROShaderModifier;

/*
 Shader modifiers are written in GLSL. This turns their code into Metal Shading Language,
 and gives each uniform they declare a place in one array of float4 at a fixed buffer
 index, so that every shader has the same uniform block whatever its modifiers are.

 MSL passes through unchanged, for modifiers written only for Metal.
 */
class VROMetalShaderTranslator {
public:

    // The float4s in the uniform block. 1 KB, well within the 4 KB of setFragmentBytes.
    static const int kUniformSlots = 64;

    explicit VROMetalShaderTranslator(const std::vector<std::shared_ptr<VROShaderModifier>> &modifiers);

    /*
     Functions that translated code calls. They go before the functions containing it.
     */
    static const char *supportSource();

    /*
     The code of a modifier in MSL. Its uniforms read `<block>.slots`.
     */
    std::string translate(const std::shared_ptr<VROShaderModifier> &modifier, const std::string &block) const;

    /*
     Set the value of each uniform: the one its binder sets if it has one, otherwise the
     one set on the material under the same name. Slots must hold kUniformSlots float4s.
     */
    void writeUniforms(float *slots, const VROGeometry *geometry, const VROMaterial *material) const;

    /*
     The names of the sampler2D uniforms, in order of declaration.
     */
    const std::vector<std::string> &getSamplers() const { return _samplers; }

private:

    struct Uniform {
        std::string name;
        VROShaderProperty type;
        int slot;
        std::shared_ptr<VROShaderModifier> modifier;
    };
    std::vector<Uniform> _uniforms;
    std::vector<std::string> _samplers;
    int _usedSlots = 0;

    void addDeclarations(const std::shared_ptr<VROShaderModifier> &modifier);
    std::string uniformExpression(const Uniform &uniform, const std::string &block) const;
};

#endif  // VRO_METAL
#endif  /* VROMetalShaderTranslator_h */
