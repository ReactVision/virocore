//
//  VROGeometrySubstrateMetal.cpp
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

#include "VROGeometrySubstrateMetal.h"
#if VRO_METAL

#include "VRORenderTargetMetal.h"

#include "VROImageUtil.h"
#include "VROGeometry.h"
#include "VROGeometrySource.h"
#include "VROGeometryElement.h"
#include "VROGeometryUtil.h"
#include "VRODriverMetal.h"
#include "VROMaterialSubstrateMetal.h"
#include "VROMaterial.h"
#include "VROLog.h"
#include "VROSharedStructures.h"
#include "VROMetalUtils.h"
#include "VROVertexBufferMetal.h"
#include "VROBoneUBOMetal.h"
#include "VROParticleUBOMetal.h"
#include "VROSkinner.h"
#include <algorithm>
#include <map>
#include <tuple>

// Vertex buffer indices, matching Shaders.metal.
static const int kVertexBufferIndex            = 0;
static const int kViewUniformsIndex            = 1;
static const int kBoneBufferIndex              = 5;
static const int kDefaultAttributesBufferIndex = 6;
static const int kParticleBufferIndex          = 7;

// Constants for the attributes a geometry may lack. Index is the shader attribute.
struct VRODefaultAttributes {
    simd_float4 normal;
    simd_float4 color;
    simd_float4 texcoord;
    simd_float4 tangent;
    simd_float4 boneWeights;
    simd_uint4  boneIndices;
};

bool VROGeometrySubstrateMetal::PipelineKey::operator<(const PipelineKey &other) const {
    return std::tie(vertexArray, vertexFunction, fragmentFunction, formats, blendMode, colorWriteMask) <
           std::tie(other.vertexArray, other.vertexFunction, other.fragmentFunction, other.formats,
                    other.blendMode, other.colorWriteMask);
}

VROGeometrySubstrateMetal::VROGeometrySubstrateMetal(const VROGeometry &geometry,
                                                     VRODriverMetal &driver) :
    _device(driver.getDevice()),
    _defaultAttributes(nil)
{
    // Augment the source list with bone-index / bone-weight sources when the
    // geometry is skinned, matching the OpenGL path in VROGeometrySubstrateOpenGL.
    std::vector<std::shared_ptr<VROGeometrySource>> sources = geometry.getGeometrySources();
    if (geometry.getSkinner()) {
        _boneUBO = std::make_unique<VROBoneUBOMetal>(_device);
        _boneUBO->update(geometry.getSkinner());
        if (geometry.getSkinner()->getBoneIndices() != nullptr) {
            sources.push_back(geometry.getSkinner()->getBoneIndices());
            sources.push_back(geometry.getSkinner()->getBoneWeights());
        }
    }

    readGeometryElements(geometry.getGeometryElements());
    readGeometrySources(sources);
}

VROGeometrySubstrateMetal::~VROGeometrySubstrateMetal() {
    for (auto &entry : _pipelineStates) {
        [entry.second release];
    }
    for (VROVertexArrayMetal &vertexArray : _vertexArrays) {
        [vertexArray.buffer release];
        [vertexArray.descriptor release];
    }
    for (VROGeometryElementMetal &element : _elements) {
        [element.buffer release];
    }
    [_defaultAttributes release];
}

#pragma mark - Reading Geometry

void VROGeometrySubstrateMetal::readGeometryElements(const std::vector<std::shared_ptr<VROGeometryElement>> &elements) {
    for (const std::shared_ptr<VROGeometryElement> &element : elements) {
        VROGeometryElementMetal elementMetal;
        elementMetal.buffer = nil;
        elementMetal.primitiveType = parsePrimitiveType(element->getPrimitiveType());
        elementMetal.indexType = (element->getBytesPerIndex() == 2) ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
        elementMetal.indexCount = 0;
        elementMetal.indexCapacity = 0;
        elementMetal.vertexArray = -1;

        // An element without data keeps its place, so that element indices still match the
        // geometry's, and draws nothing.
        std::shared_ptr<VROData> data = element->getData();
        if (data && data->getDataLength() > 0) {
            // The whole buffer, not only what the primitive count covers now: a dynamic
            // geometry raises its count later.
            elementMetal.buffer = [_device newBufferWithBytes:data->getData()
                                                       length:data->getDataLength()
                                                      options:MTLResourceStorageModeShared];
            elementMetal.indexCapacity = data->getDataLength() / element->getBytesPerIndex();
            elementMetal.indexCount =
                std::min(VROGeometryUtilGetIndicesCount(element->getPrimitiveCount(), element->getPrimitiveType()),
                         elementMetal.indexCapacity);
        }
        _elements.push_back(elementMetal);
    }
}

// Metal requires attribute offsets and strides that are multiples of 4.
static int getInterleavedSize(const std::shared_ptr<VROGeometrySource> &source) {
    return (source->getComponentsPerVertex() * source->getBytesPerComponent() + 3) & ~3;
}

/*
 Interleave the sources into one buffer. Each attribute takes its own size, not the source
 stride: for interleaved data the stride is the whole vertex, and copying it per attribute
 would read past the end of the source on the last vertex.
 */
static id <MTLBuffer> newInterleavedBuffer(id <MTLDevice> device,
                                           const std::vector<std::shared_ptr<VROGeometrySource>> &sources,
                                           int vertexCount, int stride) {
    std::vector<uint8_t> interleaved((size_t)vertexCount * stride, 0);
    int offset = 0;
    for (const std::shared_ptr<VROGeometrySource> &source : sources) {
        const int size = source->getComponentsPerVertex() * source->getBytesPerComponent();
        std::shared_ptr<VROData> data = source->getData();
        const int sourceStride = source->getDataStride();
        if (data && data->getData() && sourceStride > 0) {
            const uint8_t *bytes = (const uint8_t *)data->getData() + source->getDataOffset();
            const int available = data->getDataLength() - source->getDataOffset();
            for (int v = 0; v < vertexCount && v * sourceStride + size <= available; v++) {
                memcpy(interleaved.data() + (size_t)v * stride + offset, bytes + (size_t)v * sourceStride, size);
            }
        }
        offset += getInterleavedSize(source);
    }
    id <MTLBuffer> buffer = [device newBufferWithBytes:interleaved.data()
                                                length:interleaved.size()
                                               options:MTLResourceStorageModeShared];
    buffer.label = @"VROGeometryVertexBuffer";
    return buffer;
}

static std::vector<uint64_t> getVersions(const std::vector<std::shared_ptr<VROGeometrySource>> &sources) {
    std::vector<uint64_t> versions;
    for (const std::shared_ptr<VROGeometrySource> &source : sources) {
        std::shared_ptr<VROVertexBufferMetal> buffer =
            std::dynamic_pointer_cast<VROVertexBufferMetal>(source->getVertexBuffer());
        versions.push_back(buffer ? buffer->getVersion() : 0);
    }
    return versions;
}

static int getInterleavedStride(const std::vector<std::shared_ptr<VROGeometrySource>> &sources) {
    int stride = 0;
    for (const std::shared_ptr<VROGeometrySource> &source : sources) {
        stride += getInterleavedSize(source);
    }
    return stride;
}

static void setDefaultAttribute(MTLVertexDescriptor *descriptor, int attribute, MTLVertexFormat format, size_t offset) {
    if (descriptor.attributes[attribute].format != MTLVertexFormatInvalid) {
        return;
    }
    descriptor.attributes[attribute].format      = format;
    descriptor.attributes[attribute].offset      = offset;
    descriptor.attributes[attribute].bufferIndex = kDefaultAttributesBufferIndex;
}

void VROGeometrySubstrateMetal::readGeometrySources(const std::vector<std::shared_ptr<VROGeometrySource>> &sources) {
    // Each glTF primitive becomes one element, with its own sources: they may share buffer
    // views but have different accessor offsets and vertex counts. A source with element
    // index -1 belongs to every element that has none of its own.
    std::map<int, std::vector<std::shared_ptr<VROGeometrySource>>> sourcesByElement;
    for (const std::shared_ptr<VROGeometrySource> &source : sources) {
        sourcesByElement[source->getGeometryElementIndex()].push_back(source);
    }

    std::map<int, int> vertexArrayByElement;
    for (auto &entry : sourcesByElement) {
        const std::vector<std::shared_ptr<VROGeometrySource>> &elementSources = entry.second;
        const int stride = getInterleavedStride(elementSources);
        const int vertexCount = elementSources.front()->getVertexCount();
        if (vertexCount <= 0) {
            continue;
        }

        VROVertexArrayMetal vertexArray;
        vertexArray.buffer = newInterleavedBuffer(_device, elementSources, vertexCount, stride);

        // ARC is off, and pipelines are built from the descriptor long after this call.
        MTLVertexDescriptor *descriptor = [[MTLVertexDescriptor alloc] init];
        int offset = 0;
        for (const std::shared_ptr<VROGeometrySource> &source : elementSources) {
            const int attribute = VROGeometryUtilParseAttributeIndex(source->getSemantic());
            descriptor.attributes[attribute].format      = parseVertexFormat(source);
            descriptor.attributes[attribute].offset      = offset;
            descriptor.attributes[attribute].bufferIndex = kVertexBufferIndex;
            offset += getInterleavedSize(source);
        }
        descriptor.layouts[kVertexBufferIndex].stride       = stride;
        descriptor.layouts[kVertexBufferIndex].stepFunction = MTLVertexStepFunctionPerVertex;
        descriptor.layouts[kVertexBufferIndex].stepRate     = 1;

        setDefaultAttribute(descriptor, 1, MTLVertexFormatFloat3, offsetof(VRODefaultAttributes, normal));
        setDefaultAttribute(descriptor, 2, MTLVertexFormatFloat4, offsetof(VRODefaultAttributes, color));
        setDefaultAttribute(descriptor, 3, MTLVertexFormatFloat2, offsetof(VRODefaultAttributes, texcoord));
        setDefaultAttribute(descriptor, 4, MTLVertexFormatFloat4, offsetof(VRODefaultAttributes, tangent));
        setDefaultAttribute(descriptor, 7, MTLVertexFormatFloat4, offsetof(VRODefaultAttributes, boneWeights));
        setDefaultAttribute(descriptor, 8, MTLVertexFormatUInt4,  offsetof(VRODefaultAttributes, boneIndices));
        descriptor.layouts[kDefaultAttributesBufferIndex].stride       = sizeof(VRODefaultAttributes);
        descriptor.layouts[kDefaultAttributesBufferIndex].stepFunction = MTLVertexStepFunctionConstant;
        descriptor.layouts[kDefaultAttributesBufferIndex].stepRate     = 0;
        vertexArray.descriptor = descriptor;

        // Kept only where the data can change.
        const bool isDynamic = std::any_of(elementSources.begin(), elementSources.end(),
                                           [](const std::shared_ptr<VROGeometrySource> &source) {
            return source->getVertexBuffer() &&
                   source->getVertexBuffer()->getUsage() != VROVertexBufferUsage::Static;
        });
        if (isDynamic) {
            vertexArray.sources  = elementSources;
            vertexArray.versions = getVersions(elementSources);
        }

        vertexArrayByElement[entry.first] = (int)_vertexArrays.size();
        _vertexArrays.push_back(vertexArray);
    }

    const VRODefaultAttributes defaults = {
        { 0.0f, 0.0f, 1.0f, 0.0f },
        { 1.0f, 1.0f, 1.0f, 1.0f },
        { 0.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 0.0f, 0.0f },
        { 0.0f, 0.0f, 0.0f, 0.0f },
        { 0, 0, 0, 0 },
    };
    _defaultAttributes = [_device newBufferWithBytes:&defaults
                                              length:sizeof(defaults)
                                             options:MTLResourceStorageModeShared];
    _defaultAttributes.label = @"VRODefaultAttributes";

    auto shared = vertexArrayByElement.find(-1);
    for (int i = 0; i < (int)_elements.size(); i++) {
        auto own = vertexArrayByElement.find(i);
        if (own != vertexArrayByElement.end()) {
            _elements[i].vertexArray = own->second;
        }
        else if (shared != vertexArrayByElement.end()) {
            _elements[i].vertexArray = shared->second;
        }
    }
}

void VROGeometrySubstrateMetal::update(const VROGeometry &geometry,
                                       std::shared_ptr<VRODriver> &driver) {
    if (_boneUBO && geometry.getSkinner()) {
        _boneUBO->update(geometry.getSkinner());
    }

    bool isDynamic = false;
    for (VROVertexArrayMetal &vertexArray : _vertexArrays) {
        if (vertexArray.sources.empty()) {
            continue;
        }
        isDynamic = true;
        std::vector<uint64_t> versions = getVersions(vertexArray.sources);
        if (versions == vertexArray.versions) {
            continue;
        }
        [vertexArray.buffer release];
        vertexArray.buffer = newInterleavedBuffer(_device, vertexArray.sources,
                                                  vertexArray.sources.front()->getVertexCount(),
                                                  getInterleavedStride(vertexArray.sources));
        vertexArray.versions = versions;
    }

    // The primitive count goes with the vertices, so both change in the same frame.
    if (isDynamic) {
        const std::vector<std::shared_ptr<VROGeometryElement>> &elements = geometry.getGeometryElements();
        for (size_t i = 0; i < _elements.size() && i < elements.size(); i++) {
            _elements[i].indexCount =
                std::min(VROGeometryUtilGetIndicesCount(elements[i]->getPrimitiveCount(),
                                                        elements[i]->getPrimitiveType()),
                         _elements[i].indexCapacity);
        }
    }
}

MTLVertexFormat VROGeometrySubstrateMetal::parseVertexFormat(const std::shared_ptr<VROGeometrySource> &source) {
    const int components = source->getComponentsPerVertex();
    if (components < 1 || components > 4) {
        pabort("Vertex attributes have 1 to 4 components, not %d", components);
    }

    static const MTLVertexFormat kFloat[]  = { MTLVertexFormatFloat, MTLVertexFormatFloat2,
                                               MTLVertexFormatFloat3, MTLVertexFormatFloat4 };
    static const MTLVertexFormat kHalf[]   = { MTLVertexFormatHalf, MTLVertexFormatHalf2,
                                               MTLVertexFormatHalf3, MTLVertexFormatHalf4 };
    static const MTLVertexFormat kUChar[]  = { MTLVertexFormatUChar, MTLVertexFormatUChar2,
                                               MTLVertexFormatUChar3, MTLVertexFormatUChar4 };
    static const MTLVertexFormat kUShort[] = { MTLVertexFormatUShort, MTLVertexFormatUShort2,
                                               MTLVertexFormatUShort3, MTLVertexFormatUShort4 };
    static const MTLVertexFormat kUInt[]   = { MTLVertexFormatUInt, MTLVertexFormatUInt2,
                                               MTLVertexFormatUInt3, MTLVertexFormatUInt4 };
    static const MTLVertexFormat kUCharNormalized[]  = {
        MTLVertexFormatUCharNormalized, MTLVertexFormatUChar2Normalized,
        MTLVertexFormatUChar3Normalized, MTLVertexFormatUChar4Normalized };
    static const MTLVertexFormat kUShortNormalized[] = {
        MTLVertexFormatUShortNormalized, MTLVertexFormatUShort2Normalized,
        MTLVertexFormatUShort3Normalized, MTLVertexFormatUShort4Normalized };

    // Integers reach the shader as they are only for bone indices, the one attribute it
    // declares as integers. Any other integer attribute is a normalized fraction.
    const bool isInteger = source->getSemantic() == VROGeometrySourceSemantic::BoneIndices;
    switch (source->getBytesPerComponent()) {
        case 1:
            return (isInteger ? kUChar : kUCharNormalized)[components - 1];
        case 2:
            if (source->isFloatComponents()) {
                return kHalf[components - 1];
            }
            return (isInteger ? kUShort : kUShortNormalized)[components - 1];
        case 4:
            return (isInteger && !source->isFloatComponents() ? kUInt : kFloat)[components - 1];
        default:
            pabort("Vertex attributes have 1, 2 or 4 bytes per component, not %d", source->getBytesPerComponent());
            return MTLVertexFormatFloat;
    }
}

MTLPrimitiveType VROGeometrySubstrateMetal::parsePrimitiveType(VROGeometryPrimitiveType primitive) {
    switch (primitive) {
        case VROGeometryPrimitiveType::Triangle:
            return MTLPrimitiveTypeTriangle;
        case VROGeometryPrimitiveType::TriangleStrip:
            return MTLPrimitiveTypeTriangleStrip;
        case VROGeometryPrimitiveType::Line:
            return MTLPrimitiveTypeLine;
        case VROGeometryPrimitiveType::Point:
            return MTLPrimitiveTypePoint;
    }
    return MTLPrimitiveTypeTriangle;
}

#pragma mark - Pipelines

id <MTLRenderPipelineState> VROGeometrySubstrateMetal::pipelineState(const VROGeometryElementMetal &element,
                                                                     id <MTLFunction> vertexFunction,
                                                                     id <MTLFunction> fragmentFunction,
                                                                     const VROMetalTargetFormats &formats,
                                                                     VROBlendMode blendMode,
                                                                     MTLColorWriteMask colorWriteMask) {
    PipelineKey key;
    key.vertexArray      = element.vertexArray;
    key.vertexFunction   = (const void *)vertexFunction;
    key.fragmentFunction = (const void *)fragmentFunction;
    key.formats          = formats;
    key.blendMode        = (int)blendMode;
    key.colorWriteMask   = colorWriteMask;

    auto it = _pipelineStates.find(key);
    if (it != _pipelineStates.end()) {
        return it->second;
    }

    MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    descriptor.label = @"VROGeometry";
    descriptor.vertexFunction   = vertexFunction;
    descriptor.fragmentFunction = fragmentFunction;
    descriptor.vertexDescriptor = _vertexArrays[element.vertexArray].descriptor;
    descriptor.sampleCount      = formats.sampleCount;
    descriptor.depthAttachmentPixelFormat   = formats.depth;
    descriptor.stencilAttachmentPixelFormat = formats.stencil;

    // The mask and bloom attachments blend as the colour does, so a tone-mapped transparent
    // surface fades its mask the same way it fades its colour. OpenGL has one blend state
    // and one colour mask for all of them too.
    for (int i = 0; i < formats.colorAttachmentCount; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[i];
        attachment.pixelFormat = formats.color;
        attachment.writeMask   = colorWriteMask;
        VROMetalApplyBlendMode(attachment, blendMode);
    }

    NSError *error = nil;
    id <MTLRenderPipelineState> state = [_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    [descriptor release];
    if (!state) {
        // Cached all the same: building it again on every draw would only fail again.
        perr("Metal pipeline state for %s failed: %s",
             vertexFunction ? [vertexFunction.name UTF8String] : "a missing vertex function",
             error ? [[error localizedDescription] UTF8String] : "unknown error");
    }
    _pipelineStates[key] = state;
    return state;
}

#pragma mark - Drawing

void VROGeometrySubstrateMetal::bindVertexStage(const VROGeometry &geometry,
                                                const VROGeometryElementMetal &element,
                                                const VROMatrix4f &transform,
                                                const VROMatrix4f &normalMatrix,
                                                const VRORenderContext &context,
                                                id <MTLRenderCommandEncoder> encoder) {
    VROMatrix4f viewMatrix = context.getViewMatrix();
    VROMatrix4f projectionMatrix = context.getProjectionMatrix();
    if (geometry.isCameraEnclosure()) {
        viewMatrix = context.getEnclosureViewMatrix();
    }
    if (geometry.isScreenSpace()) {
        // Screen space geometry is specified in viewport coordinates: it does not respond
        // to the camera, and uses an orthographic projection.
        viewMatrix = VROMatrix4f();
        projectionMatrix = context.getOrthographicMatrix();
    }
    const VROMatrix4f modelview = viewMatrix.multiply(transform);

    // Copied into the command buffer, because one geometry can be drawn several times in a
    // frame with different matrices: from a light for the shadow map, once per eye, once
    // per node that shares it.
    VROViewUniforms uniforms = {};
    uniforms.normal_matrix               = toMatrixFloat4x4(normalMatrix);
    uniforms.model_matrix                = toMatrixFloat4x4(transform);
    uniforms.modelview_matrix            = toMatrixFloat4x4(modelview);
    uniforms.modelview_projection_matrix = toMatrixFloat4x4(projectionMatrix.multiply(modelview));
    uniforms.view_matrix                 = toMatrixFloat4x4(viewMatrix);
    uniforms.projection_matrix           = toMatrixFloat4x4(projectionMatrix);
    uniforms.camera_position             = toVectorFloat3(context.getCamera().getPosition());
    [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:kViewUniformsIndex];

    [encoder setVertexBuffer:_vertexArrays[element.vertexArray].buffer offset:0 atIndex:kVertexBufferIndex];
    [encoder setVertexBuffer:_defaultAttributes offset:0 atIndex:kDefaultAttributesBufferIndex];
    if (_boneUBO) {
        [encoder setVertexBuffer:_boneUBO->getBuffer() offset:0 atIndex:kBoneBufferIndex];
    }
}

void VROGeometrySubstrateMetal::drawElement(const VROGeometryElementMetal &element,
                                            id <MTLRenderCommandEncoder> encoder,
                                            int instanceCount) {
    [encoder drawIndexedPrimitives:element.primitiveType
                        indexCount:element.indexCount
                         indexType:element.indexType
                       indexBuffer:element.buffer
                 indexBufferOffset:0
                     instanceCount:instanceCount];
}

void VROGeometrySubstrateMetal::render(const VROGeometry &geometry,
                                       int elementIndex,
                                       VROMatrix4f transform,
                                       VROMatrix4f normalMatrix,
                                       float opacity,
                                       const std::shared_ptr<VROMaterial> &material,
                                       const VRORenderContext &context,
                                       std::shared_ptr<VRODriver> &driver) {
    drawMaterial(geometry, elementIndex, transform, normalMatrix, opacity, material, context, driver);
}

void VROGeometrySubstrateMetal::drawMaterial(const VROGeometry &geometry,
                                             int elementIndex,
                                             const VROMatrix4f &transform,
                                             const VROMatrix4f &normalMatrix,
                                             float opacity,
                                             const std::shared_ptr<VROMaterial> &material,
                                             const VRORenderContext &context,
                                             std::shared_ptr<VRODriver> &driver) {
    VRODriverMetal &metal = (VRODriverMetal &)(*driver);
    id <MTLRenderCommandEncoder> encoder = metal.getActiveEncoder();
    if (!encoder || elementIndex < 0 || elementIndex >= (int)_elements.size()) {
        return;
    }
    const VROGeometryElementMetal &element = _elements[elementIndex];
    if (element.indexCount <= 0 || element.vertexArray < 0) {
        return;
    }

    VROMaterialSubstrateMetal *substrate = static_cast<VROMaterialSubstrateMetal *>(material->getSubstrate(driver));
    const VROMetalTargetFormats formats = metal.getTargetFormats();
    const VROMetalRasterState &raster = metal.getRasterState();
    id <MTLFunction> fragmentFunction = substrate->getFragmentProgramForAttachments(formats.colorAttachmentCount);
    if (!substrate->getVertexProgram() || !fragmentFunction) {
        return;
    }
    id <MTLRenderPipelineState> state = pipelineState(element, substrate->getVertexProgram(), fragmentFunction,
                                                      formats, raster.blendMode, raster.colorWriteMask());
    if (!state) {
        return;
    }

    [encoder pushDebugGroup:@"VROGeometry"];
    [encoder setRenderPipelineState:state];
    metal.applyRasterState(encoder, formats);
    bindVertexStage(geometry, element, transform, normalMatrix, context, encoder);
    substrate->bindMaterialUniforms(opacity, geometry, *driver, encoder);
    bindTextures(substrate, encoder, driver);

    VROParticleUBOMetal *particles = dynamic_cast<VROParticleUBOMetal *>(geometry.getInstancedUBO().get());
    if (particles) {
        // Each draw covers a window of up to kMaxParticlesPerUBO particles.
        particles->setEncoder(encoder);
        const int numDrawCalls = particles->getNumberOfDrawCalls();
        for (int i = 0; i < numDrawCalls; i++) {
            const int instances = particles->bindDrawData(i);
            if (instances > 0) {
                drawElement(element, encoder, instances);
            }
        }
    }
    else {
        // Every lighting function declares the particle buffers, and Metal requires a buffer
        // for each declared argument. Large enough for one transform.
        static const float kNoParticles[16] = {};
        [encoder setVertexBytes:kNoParticles length:sizeof(kNoParticles) atIndex:kParticleBufferIndex];
        [encoder setFragmentBytes:kNoParticles length:sizeof(kNoParticles) atIndex:kParticleBufferIndex];
        drawElement(element, encoder);
    }
    [encoder popDebugGroup];
}

/*
 Bind a texture and its own sampler at the given fragment index. The blank texture stands
 in for one that is not available yet, such as a video before its first frame.
 */
static void bindFragmentTexture(const std::shared_ptr<VROTexture> &texture, int index,
                                id <MTLRenderCommandEncoder> encoder, std::shared_ptr<VRODriver> &driver) {
    VROTextureSubstrateMetal *substrate =
        texture ? (VROTextureSubstrateMetal *)texture->getSubstrate(0, driver, true) : nullptr;
    if (!substrate || substrate->getTexture() == nil) {
        std::shared_ptr<VROTexture> blank =
            getBlankTexture(texture ? texture->getType() : VROTextureType::Texture2D);
        substrate = blank ? (VROTextureSubstrateMetal *)blank->getSubstrate(0, driver, true) : nullptr;
    }
    if (!substrate) {
        return;
    }
    // Texture n pairs with sampler n (VRO_MATERIAL_TEXTURE_SLOTS in VROSharedStructures.h).
    [encoder setFragmentTexture:substrate->getTexture() atIndex:index];
    [encoder setFragmentSamplerState:substrate->getSampler() atIndex:index];
}

void VROGeometrySubstrateMetal::bindTextures(VROMaterialSubstrateMetal *material,
                                             id <MTLRenderCommandEncoder> encoder,
                                             std::shared_ptr<VRODriver> &driver) {
    const std::vector<std::shared_ptr<VROTexture>> &textures = material->getTextures();
    for (int i = 0; i < (int)textures.size(); i++) {
        bindFragmentTexture(textures[i], i, encoder, driver);
    }
    // The PBR maps, at 8-11.
    for (const std::pair<int, std::shared_ptr<VROTexture>> &indexed : material->getIndexedTextures()) {
        bindFragmentTexture(indexed.second, indexed.first, encoder, driver);
    }
}

#pragma mark - Silhouettes

/*
 Used by the shadow pass, into a depth-only target. The caller has bound the material's
 properties, so depth, culling and colour mask come from the driver as for any draw. With
 no fragment stage nothing could write colour, so that mask is always off.
 */
void VROGeometrySubstrateMetal::renderSilhouette(const VROGeometry &geometry,
                                                 VROMatrix4f transform,
                                                 std::shared_ptr<VROMaterial> &material,
                                                 const VRORenderContext &context,
                                                 std::shared_ptr<VRODriver> &driver) {
    VRODriverMetal &metal = (VRODriverMetal &)(*driver);
    id <MTLRenderCommandEncoder> encoder = metal.getActiveEncoder();
    if (!encoder) {
        return;
    }
    // The material is built by shared code that knows nothing of MSL, so the skinned
    // variant is a second vertex function rather than a shader modifier.
    id <MTLFunction> vertexFunction = VROMaterialSubstrateMetal::getPooledFunction(
        _boneUBO ? "silhouette_skinned_vertex" : "silhouette_vertex", metal.getLibrary());
    if (!vertexFunction) {
        return;
    }
    const VROMetalTargetFormats formats = metal.getTargetFormats();

    [encoder pushDebugGroup:@"VROSilhouette"];
    metal.applyRasterState(encoder, formats);
    for (const VROGeometryElementMetal &element : _elements) {
        if (element.indexCount <= 0 || element.vertexArray < 0) {
            continue;
        }
        id <MTLRenderPipelineState> state = pipelineState(element, vertexFunction, nil, formats,
                                                          VROBlendMode::None, MTLColorWriteMaskNone);
        if (!state) {
            continue;
        }
        [encoder setRenderPipelineState:state];
        // Silhouettes ignore lighting, so the normal matrix can be identity.
        bindVertexStage(geometry, element, transform, VROMatrix4f(), context, encoder);
        drawElement(element, encoder);
    }
    [encoder popDebugGroup];
}

/*
 Used by the portal passes to write the stencil. The material's shader decides, from the
 texture's alpha, which fragments survive.
 */
void VROGeometrySubstrateMetal::renderSilhouetteTextured(const VROGeometry &geometry,
                                                         int element,
                                                         VROMatrix4f transform,
                                                         std::shared_ptr<VROMaterial> &material,
                                                         const VRORenderContext &context,
                                                         std::shared_ptr<VRODriver> &driver) {
    drawMaterial(geometry, element, transform, VROMatrix4f(), 1.0, material, context, driver);
}

#pragma mark - Tracking Areas

void VROGeometrySubstrateMetal::renderTrackingArea(const VROGeometry &geometry,
                                                   const VROMatrix4f &transform,
                                                   uint32_t renderValue,
                                                   const VRORenderContext &context,
                                                   std::shared_ptr<VRODriver> &driver) {
    VRODriverMetal &metal = (VRODriverMetal &)(*driver);
    id <MTLRenderCommandEncoder> encoder = metal.getActiveEncoder();
    if (!encoder) {
        return;
    }
    id <MTLFunction> vertexFunction = VROMaterialSubstrateMetal::getPooledFunction(
        _boneUBO ? "tracking_area_skinned_vertex" : "tracking_area_vertex", metal.getLibrary());
    id <MTLFunction> fragmentFunction = VROMaterialSubstrateMetal::getPooledFunction(
        "tracking_area_fragment", metal.getLibrary());
    if (!vertexFunction || !fragmentFunction) {
        return;
    }
    const VROMetalTargetFormats formats = metal.getTargetFormats();
    const bool hasDepth = formats.depth != MTLPixelFormatInvalid;

    [encoder pushDebugGroup:@"VROTrackingArea"];
    [encoder setCullMode:MTLCullModeNone];
    [encoder setDepthStencilState:metal.getDepthStencilState(hasDepth, hasDepth)];
    [encoder setFragmentBytes:&renderValue length:sizeof(renderValue) atIndex:2];
    for (const VROGeometryElementMetal &element : _elements) {
        if (element.indexCount <= 0 || element.vertexArray < 0) {
            continue;
        }
        // No blending: this is an id, and blending two would give a third that belongs to
        // nothing.
        id <MTLRenderPipelineState> state = pipelineState(element, vertexFunction, fragmentFunction, formats,
                                                          VROBlendMode::None, MTLColorWriteMaskAll);
        if (!state) {
            continue;
        }
        [encoder setRenderPipelineState:state];
        bindVertexStage(geometry, element, transform, VROMatrix4f(), context, encoder);
        drawElement(element, encoder);
    }
    [encoder popDebugGroup];
}

#endif
