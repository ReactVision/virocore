//
//  VROPolyline.cpp
//  ViroRenderer
//
//  Created by Raj Advani on 10/12/16.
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

#include <vector>
#include "VROPolyline.h"
#include "VROLog.h"
#include "VROByteBuffer.h"
#include "VROLineSegment.h"
#include "VROShapeUtils.h"
#include "VROMath.h"
#include "VROVector3f.h"
#include "VROMaterial.h"
#include "VROShaderProgram.h"
#include "VROShaderModifier.h"
#include "VROGeometrySource.h"
#include "VROGeometryElement.h"
#include "VROGeometryUtil.h"
#include "VROAnimationFloat.h"

static const int kNumJointSegments = 16;
static const int kNumSegmentJointSides = 8;
static std::shared_ptr<VROShaderModifier> sPolylineShaderGeometryModifier;
static std::shared_ptr<VROShaderModifier> sPolylineShaderVertexModifier;

std::shared_ptr<VROPolyline> VROPolyline::createPolyline(std::vector<VROVector3f> &path, float thickness,
                                                         VROPolylineJoinStyle joinStyle) {
    std::vector<std::vector<VROVector3f>> paths;
    paths.push_back(path);
    return createPolyline(paths, thickness, joinStyle);
}

std::shared_ptr<VROPolyline> VROPolyline::createPolyline(std::vector<std::vector<VROVector3f>> &paths, float thickness,
                                                          VROPolylineJoinStyle joinStyle) {
    std::shared_ptr<VROPolyline> polyline = std::shared_ptr<VROPolyline>(new VROPolyline(paths, thickness, joinStyle));

    std::shared_ptr<VROMaterial> material = std::make_shared<VROMaterial>();
    material->getDiffuse().setColor({ 1.0, 1.0, 1.0, 1.0 });
    material->setCullMode(VROCullMode::None);

    polyline->setMaterials({ material });
    polyline->updateBoundingBox();
    return polyline;
}

std::shared_ptr<VROPolyline> VROPolyline::createPolyline(const VROPolylineSegments &segments, float thickness) {
    std::shared_ptr<VROPolyline> polyline = std::make_shared<VROPolyline>();
    polyline->_thickness = thickness;
    polyline->setSources(segments.sources);
    polyline->setElements(segments.elements);
    return polyline;
}

VROPolylineSegments::VROPolylineSegments(const std::vector<VROVector3f> &points,
                                         const std::vector<std::pair<int, int>> &segments) {
    std::vector<VROShapeVertexLayout> corners;
    std::vector<int> indices;
    corners.reserve(segments.size() * 4 + points.size() * kNumSegmentJointSides);
    indices.reserve(segments.size() * 6 + points.size() * (kNumSegmentJointSides - 2) * 3);
    
    // Encoded as writeCorner and writeEndcapCorner do.
    auto addCorner = [&corners](const VROVector3f &position, const VROVector3f &direction, float rotation) {
        VROShapeVertexLayout corner = {};
        corner.x = position.x;
        corner.y = position.y;
        corner.z = position.z;
        corner.nx = direction.x;
        corner.ny = direction.y;
        corner.nz = direction.z;
        corner.tx = rotation;
        corners.push_back(corner);
    };
    
    std::vector<bool> used(points.size(), false);
    for (const std::pair<int, int> &segment : segments) {
        const VROVector3f &a = points[segment.first];
        const VROVector3f &b = points[segment.second];
        const VROVector3f direction = VROLineSegment(a, b).ray();
        const int first = (int) corners.size();
        
        addCorner(a, direction.scale(-1), 0);
        addCorner(a, direction, 0);
        addCorner(b, direction.scale(-1), 0);
        addCorner(b, direction, 0);
        indices.insert(indices.end(), { first, first + 1, first + 2, first + 2, first + 1, first + 3 });
        used[segment.first] = used[segment.second] = true;
    }
    
    for (size_t p = 0; p < points.size(); p++) {
        if (!used[p]) {
            continue;
        }
        const int first = (int) corners.size();
        for (int i = 0; i < kNumSegmentJointSides; i++) {
            addCorner(points[p], { 1, 0, 0 }, i * 2 * M_PI / kNumSegmentJointSides);
            if (i >= 2) {
                indices.insert(indices.end(), { first, first + i - 1, first + i });
            }
        }
    }
    
    std::shared_ptr<VROData> vertexData = std::make_shared<VROData>((void *) corners.data(),
                                                                    (int) (corners.size() * sizeof(VROShapeVertexLayout)));
    sources = VROShapeUtilBuildGeometrySources(vertexData, corners.size());
    
    std::shared_ptr<VROData> indexData = std::make_shared<VROData>((void *) indices.data(),
                                                                   (int) (indices.size() * sizeof(int)));
    elements.push_back(std::make_shared<VROGeometryElement>(indexData, VROGeometryPrimitiveType::Triangle,
                                                            (int) indices.size() / 3, (int) sizeof(int)));
}

VROPolyline::VROPolyline() {
    std::shared_ptr<VROMaterial> material = std::make_shared<VROMaterial>();
    material->getDiffuse().setColor({ 1.0, 1.0, 1.0, 1.0 });
    material->setCullMode(VROCullMode::None);
    setMaterials({ material });
}

VROPolyline::VROPolyline(std::vector<std::vector<VROVector3f>> paths, float thickness, VROPolylineJoinStyle joinStyle) :
    _thickness(thickness),
    _paths(paths),
    _joinStyle(joinStyle) {
        
    update();
}

void VROPolyline::setJoinStyle(VROPolylineJoinStyle joinStyle) {
    _joinStyle = joinStyle;
    update();
}

void VROPolyline::setPaths(std::vector<std::vector<VROVector3f>> &paths) {
    _paths = paths;
    update();
}

void VROPolyline::update() {
    std::vector<std::shared_ptr<VROGeometrySource>> sources;
    std::vector<std::shared_ptr<VROGeometryElement>> elements;
    buildGeometry(_paths, _joinStyle, sources, elements);
    
    setSources(sources);
    setElements(elements);
    updateBoundingBox();
}

void VROPolyline::appendPoint(VROVector3f point) {
    std::vector<std::shared_ptr<VROGeometrySource>> sources = getGeometrySources();
    std::vector<std::shared_ptr<VROGeometryElement>> elements = getGeometryElements();
    
    // Encode the new data into a VROByteBuffer
    VROByteBuffer buffer;
    size_t numCorners = 0;
    if (isEmpty()) {
        numCorners += encodeCircularEndcap(point, {1, 0, 0}, true, true, buffer);
    }
    else {
        VROVector3f lastPoint = getLastPoint();
        VROLineSegment segment({lastPoint.x, lastPoint.y, lastPoint.z}, {point.x, point.y, point.z});
        numCorners += encodeQuad(segment, true, true, buffer);
        numCorners += encodeCircularEndcap(point, segment.ray(), true, true, buffer);
    }
    
    // If there are no sources, create new ones
    if (sources.empty()) {
        std::shared_ptr<VROData> vertexData = std::make_shared<VROData>((void *) buffer.getData(), buffer.getPosition());
        sources = VROShapeUtilBuildGeometrySources(vertexData, numCorners);
        elements = { buildElement(numCorners) };
        
        setSources(sources);
        setElements(elements);
    }
    // Otherwise add to the existing sources
    else {
        std::vector<std::shared_ptr<VROGeometrySource>> newSources;
        std::vector<std::shared_ptr<VROGeometryElement>> newElements;
        
        std::shared_ptr<VROData> existingVertexData = sources[0]->getData();
        size_t newDataSize = existingVertexData->getDataLength() + buffer.getPosition();
        char *newData = (char *) malloc(newDataSize);
        std::shared_ptr<VROData> newVertexData = std::make_shared<VROData>(newData, newDataSize);
        
        VROByteBuffer vertexDataBuffer(newVertexData->getData(), newVertexData->getDataLength(), false);
        vertexDataBuffer.writeBytes(existingVertexData->getData(), existingVertexData->getDataLength());
        vertexDataBuffer.writeBytes(buffer.getData(), buffer.getPosition());
        
        for (std::shared_ptr<VROGeometrySource> &source : sources) {
            std::shared_ptr<VROGeometrySource> newSource = std::make_shared<VROGeometrySource>(newVertexData,
                                                                                               source->getSemantic(),
                                                                                               source->getVertexCount() + numCorners,
                                                                                               source->isFloatComponents(),
                                                                                               source->getComponentsPerVertex(),
                                                                                               source->getBytesPerComponent(),
                                                                                               source->getDataOffset(),
                                                                                               source->getDataStride());
            newSources.push_back(newSource);
        }
        
        size_t numNewVertices = sources[0]->getVertexCount() + numCorners;
        newElements = { buildElement(numNewVertices) };
        
        setSources(newSources);
        setElements(newElements);
    }
    updateBoundingBox();
}

bool VROPolyline::isEmpty() const {
    const std::vector<std::shared_ptr<VROGeometrySource>> &sources = getGeometrySources();
    if (sources.empty()) {
        return true;
    }
    
    std::shared_ptr<VROGeometrySource> position = sources[0];
    return position->getVertexCount() == 0;
}

VROVector3f VROPolyline::getLastPoint() const {
    const std::vector<std::shared_ptr<VROGeometrySource>> &sources = getGeometrySources();
    if (sources.empty()) {
        return {};
    }
    
    std::shared_ptr<VROGeometrySource> vertexSource = sources[0];
    if (vertexSource->getVertexCount() == 0) {
        return {};
    }
    
    std::shared_ptr<VROData> data = vertexSource->getData();
    int lastPosition = (vertexSource->getVertexCount() - 1) * vertexSource->getDataStride();
    
    VROByteBuffer buffer((char *)data->getData() + lastPosition, vertexSource->getDataStride());
    VROVector3f point(buffer.readFloat(), buffer.readFloat(), buffer.readFloat());
    return point;
}

void VROPolyline::buildGeometry(std::vector<std::vector<VROVector3f>> &paths,
                                VROPolylineJoinStyle joinStyle,
                                std::vector<std::shared_ptr<VROGeometrySource>> &sources,
                                std::vector<std::shared_ptr<VROGeometryElement>> &elements) {

    VROByteBuffer buffer;
    size_t numVertices = 0;
    for (std::vector<VROVector3f> &path : paths) {
        if (!path.empty()) {
            numVertices = numVertices + encodeLine(path, joinStyle, buffer);
        }
    }
    std::shared_ptr<VROData> vertexData = std::make_shared<VROData>((void *) buffer.getData(), buffer.getPosition());

    std::vector<std::shared_ptr<VROGeometrySource>> genSources = VROShapeUtilBuildGeometrySources(vertexData, numVertices);
    for (std::shared_ptr<VROGeometrySource> source : genSources) {
        sources.push_back(source);
    }

    elements.push_back(buildElement(numVertices));
}

std::shared_ptr<VROGeometryElement> VROPolyline::buildElement(size_t numCorners) {
    // On the heap: a world mesh's debug lines reach hundreds of thousands of corners,
    // which overflowed the render thread's stack as a variable-length array.
    std::vector<int> indices(numCorners);
    for (size_t i = 0; i < numCorners; i++) {
        indices[i] = (int) i;
    }
    
    std::shared_ptr<VROData> indexData = std::make_shared<VROData>((void *) indices.data(), sizeof(int) * numCorners);
    std::shared_ptr<VROGeometryElement> element = std::make_shared<VROGeometryElement>(indexData,
                                                                                       VROGeometryPrimitiveType::TriangleStrip,
                                                                                       VROGeometryUtilGetPrimitiveCount((int) numCorners, VROGeometryPrimitiveType::TriangleStrip),
                                                                                       sizeof(int));
    return element;
}

size_t VROPolyline::encodeLine(const std::vector<VROVector3f> &path,
                               VROPolylineJoinStyle joinStyle,
                               VROByteBuffer &outBuffer) {
    
    size_t numCorners = 0;
    const size_t pathSize = path.size();

    VROVector3f unit(1, 0, 0);
    VROLineSegment lastSegment({0, 0, 0}, unit);
    for (size_t i = 1; i < pathSize; i++) {
        const VROVector3f &previousCoord = path[i - 1];
        const VROVector3f &currentCoord = path[i];
        
        // Encode the start cap. The start of the path always features a round endcap.
        // All other connections between segments depend on the join style.
        if (i == 1 || joinStyle == VROPolylineJoinStyle::Round) {
            numCorners += encodeCircularEndcap(previousCoord, lastSegment.ray(), true, true, outBuffer);
        }
        
        // Encode the segment (quad) itself
        VROLineSegment nextSegment = VROLineSegment(previousCoord, currentCoord);
        numCorners += encodeQuad(nextSegment, true, true, outBuffer);
        
        lastSegment = nextSegment;
    }
    
    // The end of the segment always features a round endcap
    const VROVector3f &lastCoord = path.back();
    numCorners += encodeCircularEndcap(lastCoord, lastSegment.ray(), true, true, outBuffer);
    
    return numCorners;
}

size_t VROPolyline::encodeQuad(VROLineSegment segment,
                               bool beginDegenerate, bool endDegenerate, VROByteBuffer &buffer) {
    
    size_t numCorners = 4;
    if (beginDegenerate) {
        ++numCorners;
    }
    if (endDegenerate) {
        ++numCorners;
    }
    
    buffer.grow(numCorners * sizeof(VROShapeVertexLayout));
    
    VROVector3f positiveDirection = segment.ray();
    VROVector3f negativeDirection = positiveDirection.scale(-1);

    if (beginDegenerate) {
        writeCorner(segment.getA(), negativeDirection, buffer);
    }
    
    writeCorner(segment.getA(), negativeDirection, buffer);
    writeCorner(segment.getA(), positiveDirection, buffer);
    
    writeCorner(segment.getB(), negativeDirection, buffer);
    writeCorner(segment.getB(), positiveDirection, buffer);
    
    if (endDegenerate) {
        writeCorner(segment.getB(), positiveDirection, buffer);
    }
    
    return numCorners;
}

size_t VROPolyline::encodeCircularEndcap(VROVector3f center, VROVector3f direction,
                                         bool beginDegenerate, bool endDegenerate, VROByteBuffer &buffer) {
    size_t numCorners = 2 * (kNumJointSegments + 1);
    if (beginDegenerate) {
        ++numCorners;
    }
    if (endDegenerate) {
        ++numCorners;
    }
    
    buffer.grow(numCorners * sizeof(VROShapeVertexLayout));
    if (beginDegenerate) {
        writeEndcapCorner(center, direction, 0, buffer);
    }
    for (int i = 0; i < kNumJointSegments; ++i) {
        // Write the endcap circle by rendering two points per rotation increment:
        // one at the center of the circle, and one at the radius of the circle. The
        // shader will perform the rotation across the appropriate axis, given the
        // angle.
        float rotation = i * 2 * M_PI / kNumJointSegments;
        writeEndcapCorner(center, direction, rotation, buffer);
        writeEndcapCorner(center, { 0, 0, 0 }, rotation, buffer);
    }
    
    // Close the circle
    writeEndcapCorner(center, direction, 2 * M_PI, buffer);
    writeEndcapCorner(center, { 0, 0, 0 }, 2 * M_PI, buffer);
    if (endDegenerate) {
        writeEndcapCorner(center, { 0, 0, 0, }, 2 * M_PI, buffer);
    }
    
    return numCorners;
}

void VROPolyline::writeCorner(VROVector3f position, VROVector3f direction, VROByteBuffer &buffer) {
    buffer.writeFloat(position.x);
    buffer.writeFloat(position.y);
    buffer.writeFloat(position.z);
    buffer.writeFloat(0); // u
    buffer.writeFloat(0); // v

    // We encode the direction of the polyline (normalized) in the normal slot.
    // The shader will use the direction to compute the vector along which to
    // stroke the line (e.g. the vector across which the thickness of the line
    // spans).
    buffer.writeFloat(direction.x); // nx
    buffer.writeFloat(direction.y); // ny
    buffer.writeFloat(direction.z); // nz
    buffer.writeFloat(0); // tx
    buffer.writeFloat(0); // ty
    buffer.writeFloat(0); // tz
    buffer.writeFloat(0); // tw
}

void VROPolyline::writeEndcapCorner(VROVector3f position, VROVector3f direction, float rotation, VROByteBuffer &buffer) {
    buffer.writeFloat(position.x);
    buffer.writeFloat(position.y);
    buffer.writeFloat(position.z);
    buffer.writeFloat(0); // u
    buffer.writeFloat(0); // v
    
    // We encode the direction of the polyline (normalized) in the normal slot.
    // The shader will use the direction to compute the orientation of the endcap.
    buffer.writeFloat(direction.x); // nx
    buffer.writeFloat(direction.y); // ny
    buffer.writeFloat(direction.z); // nz
    
    // Encode the rotation in the tangent.x vector (this is an arbitrary choice).
    // The shader uses this angle of rotation to determine what triangle in the
    // endcap circle we are drawing.
    buffer.writeFloat(rotation); // tx
    buffer.writeFloat(0); // ty
    buffer.writeFloat(0); // tz
    buffer.writeFloat(0); // tw
}

void VROPolyline::setThickness(float thickness) {
    animate(std::make_shared<VROAnimationFloat>([](VROAnimatable *const animatable, float v) {
        ((VROPolyline *)animatable)->_thickness = v;
    }, _thickness, thickness));
}

void VROPolyline::setMaterials(std::vector<std::shared_ptr<VROMaterial>> materials) {
    createPolylineShaderModifiers();

    if (!materials.front()->hasShaderModifier(sPolylineShaderGeometryModifier)) {
        materials.front()->addShaderModifier(sPolylineShaderGeometryModifier);
    }
    if (!materials.front()->hasShaderModifier(sPolylineShaderVertexModifier)) {
        materials.front()->addShaderModifier(sPolylineShaderVertexModifier);
    }
    materials.front()->setCullMode(VROCullMode::None);
    VROGeometry::setMaterials(materials);
}

void VROPolyline::createPolylineShaderModifiers() {
    /*
     Modifiers that stroke a line and create circular endcaps. There is a Geometry
     and a Vertex component.
     
     For the straight segments of a line, the normal attribute is actually the
     direction of the segment. We can use that along with the camera's view vector
     to compute a plane. The normal of that plane then represents the vector along the
     width of the line (e.g. the vector along which the 'thickness' of the line is
     applied). Effectively this amounts to 'billboarding' each 2D line segment.
     
     Endcaps work similarly, except we encode a rotation value in _geometry.tangent.x.
     That rotation indicates which triangle in the circle we are currently rendering.
     We compute the width vector (stroke_offset) just as before, except this time we
     rotate it by that angle, across the the axis defined by the camera view vector.
     This effectively billboards the circular endcap (we're rotating the polyline
     direction vector about the camera view vector as we create each triangle in the
     endcap circle).
     
     Lastly, we input the *correct* normal vector at the end of this modifier to that
     lighting works as expected.
     */
    if (!sPolylineShaderGeometryModifier) {
        std::vector<std::string> geometryCode = {
            "uniform float thickness;",
            "vec4 world_position = _transforms.model_matrix * vec4(_geometry.position, 1.0);",
            "vec3 camera_ray = normalize(world_position.xyz - camera_position);",
            "vec4 line_dir = normal_matrix * vec4(_geometry.normal, 0.0);",
            "vec3 stroke_offset_dir = cross(camera_ray, line_dir.xyz);",
            
            "highp vec3 world_vertex_offset = vec3(0.0);",
            
            // Ensure we are not dealing with a 0 length vector (creates NaN when normalizing)
            "if (length(stroke_offset_dir) > 0.0) {",
            "   highp vec3 stroke_offset = normalize(stroke_offset_dir) * (thickness / 2.0);"
            "   highp float angle = _geometry.tangent.x;"
            "   if (angle > 0.0) {",
            "      highp vec3 axis = camera_ray;",
            "      highp float s = sin(angle);",
            "      highp float c = cos(angle);",
            "      highp float oc = 1.0 - c;",
            "      highp mat3 rotation = mat3(oc * axis.x * axis.x + c,           oc * axis.x * axis.y - axis.z * s,  oc * axis.z * axis.x + axis.y * s,",
            "                                 oc * axis.x * axis.y + axis.z * s,  oc * axis.y * axis.y + c,           oc * axis.y * axis.z - axis.x * s,",
            "                                 oc * axis.z * axis.x - axis.y * s,  oc * axis.y * axis.z + axis.x * s,  oc * axis.z * axis.z + c);",
            "      world_vertex_offset = rotation * stroke_offset;",
            "   } else {",
            "      world_vertex_offset = stroke_offset;",
            "   }",
            "}",
            // Set the normal to the inverse of the camera vector (since we're billboarding)
            "_geometry.normal = -camera_ray;"
        };

        sPolylineShaderGeometryModifier = std::make_shared<VROShaderModifier>(VROShaderEntryPoint::Geometry, geometryCode);
        sPolylineShaderGeometryModifier->setUniformBinder("thickness", VROShaderProperty::Float,
                                                          [](VROUniform *uniform,
                                                             const VROGeometry *geometry, const VROMaterial *material) {
            const VROPolyline *polyline = dynamic_cast<const VROPolyline *>(geometry);
            uniform->setFloat(polyline->getThickness());
        });
        sPolylineShaderGeometryModifier->setName("line_g");
        
        /*
         The Vertex component simply adds the computed vertex offset to the world position.
         */
        std::vector<std::string> vertexCode = {
            "_vertex.position = _transforms.projection_matrix * _transforms.view_matrix * (vec4(world_vertex_offset, 0.0) + world_position);",
        };
        sPolylineShaderVertexModifier = std::make_shared<VROShaderModifier>(VROShaderEntryPoint::Vertex, vertexCode);
        sPolylineShaderVertexModifier->setName("line_v");
    }
}
