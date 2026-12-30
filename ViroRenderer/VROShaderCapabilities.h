//
//  VROShaderCapabilities.hpp
//  ViroKit
//
//  Created by Raj Advani on 8/16/17.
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

#ifndef VROShaderCapabilities_hpp
#define VROShaderCapabilities_hpp

#include <string>
#include <vector>
#include <memory>
#include "VROVector3f.h"

class VRORenderContext;
class VROMaterial;
class VROLight;
enum class VROLightingModel;
enum class VROStereoMode;

enum class VRODiffuseTextureType {
    None,
    YCbCr,
    Normal,
    Cube,
    Text,
};

/*
 Defines the capabilities a shader requires for rendering a given VROMaterial.
 This is derived from a VROMaterial via
 VROShaderCapabilities::deriveMaterialCapabilitiesKey(VROMaterial).
 */
struct VROMaterialShaderCapabilities {

    // Fields used for comparison
    VROLightingModel lightingModel;
    VRODiffuseTextureType diffuseTexture;
    VROStereoMode diffuseTextureStereoMode;
    bool diffuseEGLModifier;
    bool specularTexture;
    bool normalTexture;
    bool reflectiveTexture;
    bool roughnessMap, metalnessMap, aoMap;
    bool textureTransform;
    bool emissiveTexture;
    bool emissiveEGLModifier;
    bool ignoresDiffuseAlpha;
    bool aoTexcoord1;
    bool bloom;
    bool postProcessMask;
    bool receivesShadows;
    bool chromaKeyFiltering;
    int chromaKeyRed, chromaKeyGreen, chromaKeyBlue;
    int chromaKeyThreshold, chromaKeySmoothing; // In thousandths
    std::string additionalModifierKeys;
    
    bool operator< (const VROMaterialShaderCapabilities& r) const {
        return std::tie(lightingModel, diffuseTexture, diffuseTextureStereoMode,
                        diffuseEGLModifier, specularTexture, normalTexture, reflectiveTexture,
                        roughnessMap, metalnessMap, aoMap, textureTransform, emissiveTexture, emissiveEGLModifier, ignoresDiffuseAlpha, aoTexcoord1, bloom, postProcessMask,
                        receivesShadows,
                        chromaKeyFiltering, chromaKeyRed, chromaKeyGreen, chromaKeyBlue,
                        chromaKeyThreshold, chromaKeySmoothing,
                        additionalModifierKeys) <
                std::tie(r.lightingModel, r.diffuseTexture, r.diffuseTextureStereoMode,
                         r.diffuseEGLModifier, r.specularTexture, r.normalTexture, r.reflectiveTexture,
                         r.roughnessMap, r.metalnessMap, r.aoMap, r.textureTransform, r.emissiveTexture, r.emissiveEGLModifier, r.ignoresDiffuseAlpha, r.aoTexcoord1, r.bloom, r.postProcessMask,
                         r.receivesShadows,
                         r.chromaKeyFiltering, r.chromaKeyRed, r.chromaKeyGreen, r.chromaKeyBlue,
                         r.chromaKeyThreshold, r.chromaKeySmoothing,
                         r.additionalModifierKeys);
    }
};

/*
 Defines the capabilities a shader requires for rendering a given lighting
 environment. This is derived from a VRORenderContext and set of Lights via
 VROShaderCapabilities::deriveLightingCapabilitiesKey(VRORenderContext, Lights).
 */
struct VROLightingShaderCapabilities {
    bool shadows;
    bool hdr;
    bool pbr;
    bool bloom;  // Pipeline-level bloom: the HDR target has a bloom color attachment
    bool diffuseIrradiance;
    bool specularIrradiance;
    bool arOcclusion;  // AR depth-based occlusion (LiDAR on iOS, ARCore depth on Android)

    bool operator< (const VROLightingShaderCapabilities &r) const {
        return std::tie(  shadows,   hdr,   pbr,   bloom,   diffuseIrradiance,   specularIrradiance,   arOcclusion)
             < std::tie(r.shadows, r.hdr, r.pbr, r.bloom, r.diffuseIrradiance, r.specularIrradiance, r.arOcclusion);
    }
    bool operator== (const VROLightingShaderCapabilities& r) const {
        return shadows == r.shadows &&
               hdr == r.hdr &&
               pbr == r.pbr &&
               bloom == r.bloom &&
               diffuseIrradiance == r.diffuseIrradiance &&
               specularIrradiance == r.specularIrradiance &&
               arOcclusion == r.arOcclusion;
    }
    bool operator!= (const VROLightingShaderCapabilities& r) const {
        return shadows != r.shadows ||
               hdr != r.hdr ||
               pbr != r.pbr ||
               bloom != r.bloom ||
               diffuseIrradiance != r.diffuseIrradiance ||
               specularIrradiance != r.specularIrradiance ||
               arOcclusion != r.arOcclusion;
    }
};

/*
 Defines the capabilities of a VROShaderProgram. These capabilities are a function
 of the VROMaterial being rendered and its lighting environment. Each frame, before
 rendering a VROMaterial, we derive the capabilities it and the current lighting
 environment require in a shader. Once we have the VROShaderCapabilities, we use the
 VROShaderFactory to find a capable VROShaderProgram.
 */
class VROShaderCapabilities {
public:
    VROMaterialShaderCapabilities materialCapabilities;
    VROLightingShaderCapabilities lightingCapabilities;
    
    bool operator< (const VROShaderCapabilities& r) const {
        return std::tie(materialCapabilities, lightingCapabilities) <
               std::tie(r.materialCapabilities, r.lightingCapabilities);
    }
    
    /*
     Derive a key that comprehensively identifies the *capabilities* that the shader
     rendering these lights need. For example, a set of lights that require shadow
     map support will differ from a set of lights that do not.
     */
    static VROLightingShaderCapabilities deriveLightingCapabilitiesKey(const std::vector<std::shared_ptr<VROLight>> &lights,
                                                                       const VRORenderContext &context);
    
    /*
     Derive a key that comprehensively identifies the *capabilities* that the shader
     rendering this material would need. For example, a material that requires
     stereo rendering, or a material that requires textures, will have a key that
     differs from materials that do not.
     */
    static VROMaterialShaderCapabilities deriveMaterialCapabilitiesKey(const VROMaterial &material);
    
};

#endif /* VROShaderCapabilities_hpp */
