//
//  VROGeometrySubstrateMetal.h
//  ViroRenderer
//
//  Created by Raj Advani on 11/18/15.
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

#ifndef VROGeometrySubstrateMetal_h
#define VROGeometrySubstrateMetal_h

#include "VRODefines.h"
#if VRO_METAL

#include "VROGeometrySubstrate.h"
#include "VROGeometrySource.h"
#include "VROGeometryElement.h"
#include <vector>
#include <memory>
#include <map>
#include <Metal/Metal.h>
#include <MetalKit/MetalKit.h>

#include "VROBoneUBOMetal.h"
#include "VROMetalRasterState.h"

class VROGeometry;
class VROMaterial;
class VROGeometrySource;
class VROGeometryElement;
class VRORenderContext;
class VRODriver;
class VRODriverMetal;
class VROMaterialSubstrateMetal;

/*
 The vertices of one geometry element (or of every element, when the geometry does not
 give each its own), interleaved into a single buffer.
 */
struct VROVertexArrayMetal {
    id <MTLBuffer> buffer = nil;
    MTLVertexDescriptor *descriptor = nil;

    // What the buffer was gathered from, so a dynamic geometry can be gathered again.
    std::vector<std::shared_ptr<VROGeometrySource>> sources;
    std::vector<uint64_t> versions;
};

struct VROGeometryElementMetal {
    id <MTLBuffer> buffer;
    MTLPrimitiveType primitiveType;
    int indexCount;
    MTLIndexType indexType;
    // How many indices the buffer holds, the most indexCount can grow to.
    int indexCapacity;
    // Index into _vertexArrays.
    int vertexArray;
};

/*
 Metal representation of a VROGeometry. 
 
 The VROGeometrySources of each element are interleaved into one MTLBuffer, described by
 one MTLVertexDescriptor and bound at vertex buffer index 0.
 
 For each VROGeometryElement, we create a VROGeometryElementMetal, which contains all the
 information necessary for [renderEncoder drawIndexedPrimitives] using that buffer.
 */
class VROGeometrySubstrateMetal : public VROGeometrySubstrate {
    
public:
    
    VROGeometrySubstrateMetal(const VROGeometry &geometry,
                              VRODriverMetal &driver);
    virtual ~VROGeometrySubstrateMetal();
    
    /*
     Per-frame upload: bone transforms, and the vertices and primitive counts of dynamic
     geometry. Each upload goes to a new buffer, because frames in flight still read the
     previous one.
     */
    void update(const VROGeometry &geometry,
                std::shared_ptr<VRODriver> &driver) override;

    void render(const VROGeometry &geometry,
                int elementIndex,
                VROMatrix4f transform,
                VROMatrix4f normalMatrix,
                float opacity,
                const std::shared_ptr<VROMaterial> &material,
                const VRORenderContext &context,
                std::shared_ptr<VRODriver> &driver) override;

    void renderTrackingArea(const VROGeometry &geometry,
                            const VROMatrix4f &transform,
                            uint32_t renderValue,
                            const VRORenderContext &context,
                            std::shared_ptr<VRODriver> &driver) override;

    void renderSilhouette(const VROGeometry &geometry,
                          VROMatrix4f transform,
                          std::shared_ptr<VROMaterial> &material,
                          const VRORenderContext &context,
                          std::shared_ptr<VRODriver> &driver) override;

    void renderSilhouetteTextured(const VROGeometry &geometry,
                                  int element,
                                  VROMatrix4f transform,
                                  std::shared_ptr<VROMaterial> &material,
                                  const VRORenderContext &context,
                                  std::shared_ptr<VRODriver> &driver) override;

private:

    /*
     Everything a pipeline state depends on. The target's attachments, the blend mode and
     the colour mask are only known when a draw is encoded, so pipelines are built then.
     The functions are kept alive by VROMaterialSubstrateMetal's pools.
     */
    struct PipelineKey {
        int vertexArray;
        const void *vertexFunction;
        const void *fragmentFunction;
        VROMetalTargetFormats formats;
        int blendMode;
        NSUInteger colorWriteMask;

        bool operator<(const PipelineKey &other) const;
    };

    id <MTLDevice> _device;
    std::vector<VROVertexArrayMetal> _vertexArrays;
    std::vector<VROGeometryElementMetal> _elements;
    std::map<PipelineKey, id <MTLRenderPipelineState>> _pipelineStates;

    /*
     Bone transforms, bound at vertex buffer index 5. Null unless the geometry has a
     VROSkinner.
     */
    std::unique_ptr<VROBoneUBOMetal> _boneUBO;

    /*
     Attributes the shaders declare and the geometry does not have (a VROBox has no
     vertex colours) read a constant from this buffer.
     */
    id <MTLBuffer> _defaultAttributes;

    void readGeometryElements(const std::vector<std::shared_ptr<VROGeometryElement>> &elements);
    void readGeometrySources(const std::vector<std::shared_ptr<VROGeometrySource>> &sources);

    static MTLVertexFormat parseVertexFormat(const std::shared_ptr<VROGeometrySource> &source);
    static MTLPrimitiveType parsePrimitiveType(VROGeometryPrimitiveType primitive);

    /*
     The pipeline state for drawing the given element with the given functions into the
     given attachments. Nil, with the reason logged, if Metal rejects it.
     */
    id <MTLRenderPipelineState> pipelineState(const VROGeometryElementMetal &element,
                                              id <MTLFunction> vertexFunction,
                                              id <MTLFunction> fragmentFunction,
                                              const VROMetalTargetFormats &formats,
                                              VROBlendMode blendMode,
                                              MTLColorWriteMask colorWriteMask);

    /*
     Bind the view uniforms, bones and vertices an element's vertex stage reads.
     */
    void bindVertexStage(const VROGeometry &geometry,
                         const VROGeometryElementMetal &element,
                         const VROMatrix4f &transform,
                         const VROMatrix4f &normalMatrix,
                         const VRORenderContext &context,
                         id <MTLRenderCommandEncoder> encoder);

    /*
     Draw an element with a material's own shaders and textures, using the raster state
     recorded on the driver.
     */
    void drawMaterial(const VROGeometry &geometry,
                      int elementIndex,
                      const VROMatrix4f &transform,
                      const VROMatrix4f &normalMatrix,
                      float opacity,
                      const std::shared_ptr<VROMaterial> &material,
                      const VRORenderContext &context,
                      std::shared_ptr<VRODriver> &driver);

    void bindTextures(VROMaterialSubstrateMetal *material,
                      id <MTLRenderCommandEncoder> encoder,
                      std::shared_ptr<VRODriver> &driver);

    static void drawElement(const VROGeometryElementMetal &element,
                            id <MTLRenderCommandEncoder> encoder,
                            int instanceCount = 1);

};

#endif
#endif /* VROGeometrySubstrateMetal_h */
