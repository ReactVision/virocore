//
//  VROPencil.m
//  ViroRenderer
//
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

#include "VROPencil.h"
#include "VROPhysicsBody.h"
#include "VRONode.h"
#include "VROPolyline.h"
#include "VROMaterial.h"

VROPencil::~VROPencil() {
}

void VROPencil::draw(VROVector3f from, VROVector3f to) {
    const int first = (int) _points.size();
    _points.push_back(from);
    _points.push_back(to);
    _segments.push_back({ first, first + 1 });
}

void VROPencil::draw(std::shared_ptr<const VROPolylineSegments> lines) {
    if (lines) {
        _lineSets.push_back(lines);
    }
}

void VROPencil::clear() {
    _points.clear();
    _segments.clear();
    _lineSets.clear();
    _brushColor = { 1, 0, 0 };
}

void VROPencil::render(const VRORenderContext &context, std::shared_ptr<VRODriver> &driver) {
    if (!_material) {
        _material = std::make_shared<VROMaterial>();
        _material->getDiffuse().setColor(VROVector4f(_brushColor.x, _brushColor.y, _brushColor.z, 1.0));
        _materialColor = _brushColor;
        _material->setCullMode(VROCullMode::None);
        _material->setLightingModel(VROLightingModel::Constant);
        _material->setWritesToDepthBuffer(false);
        _material->setReadsFromDepthBuffer(_depthTestEnabled);
    }
    if (_material->getReadsFromDepthBuffer() != _depthTestEnabled) {
        _material->setReadsFromDepthBuffer(_depthTestEnabled);
    }
    if (!_materialColor.isEqual(_brushColor)) {
        _material->getDiffuse().setColor(VROVector4f(_brushColor.x, _brushColor.y, _brushColor.z, 1.0));
        _materialColor = _brushColor;
    }

    std::vector<std::shared_ptr<VROPolyline>> polylines;

    // Swapping the map releases every set that was not drawn this time.
    std::map<std::shared_ptr<const VROPolylineSegments>, std::shared_ptr<VROPolyline>> lineSetPolylines;
    for (const std::shared_ptr<const VROPolylineSegments> &lines : _lineSets) {
        std::shared_ptr<VROPolyline> polyline = _lineSetPolylines[lines];
        if (!polyline || polyline->getThickness() != _brushThickness) {
            polyline = VROPolyline::createPolyline(*lines, _brushThickness);
            polyline->setMaterials({ _material });
        }
        lineSetPolylines[lines] = polyline;
        polylines.push_back(polyline);
    }
    _lineSetPolylines.swap(lineSetPolylines);

    if (!_segments.empty()) {
        polylines.push_back(VROPolyline::createPolyline(VROPolylineSegments(_points, _segments), _brushThickness));
        polylines.back()->setMaterials({ _material });
    }
    if (polylines.empty()) {
        return;
    }

    _material->bindShader(0, {}, context, driver);
    _material->bindProperties(driver);
    for (const std::shared_ptr<VROPolyline> &polyline : polylines) {
        polyline->render(0, _material, VROMatrix4f::identity(), VROMatrix4f::identity(),
                         1.0, context, driver);
    }
}
