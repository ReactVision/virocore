//
//  VRORiveContentSurface.cpp
//  ViroRenderer
//
//  The parts of VRORiveContent that touch scene objects: setting a material up
//  to show the texture, and mapping a hit on a VROSurface back to it.
//

#include "VRORiveContent.h"

#include "VROHitTestResult.h"
#include "VROMaterial.h"
#include "VROMatrix4f.h"
#include "VRONode.h"
#include "VROSurface.h"
#include "VROTexture.h"
#include "VROVector3f.h"

#include <cmath>

void VRORiveContent::applyTo(const std::shared_ptr<VROMaterial> &material) const {
    material->getDiffuse().setColor({ 1.0, 1.0, 1.0, 1.0 });
    material->getDiffuse().setTexture(getTexture());
    material->setLightingModel(VROLightingModel::Constant);
    material->setBlendMode(VROBlendMode::PremultiplyAlpha);
    material->setNeedsToneMapping(false);
}

bool VRORiveContent::getPointerPosition(const VROVector3f &worldLocation,
                                        const VROMatrix4f &surfaceTransform,
                                        const VROSurface &surface,
                                        float *outXPx, float *outYPx) const {
    const float width = surface.getWidth();
    const float height = surface.getHeight();
    if (!(width > 0.0f) || !(height > 0.0f)) {
        return false;
    }
    // Solve world = origin + local.x * xAxis + local.y * yAxis for the point of
    // the surface's plane nearest the hit. VROMatrix4f::invert() does not report
    // a singular matrix, and a surface flattened in z has one.
    const VROVector3f xAxis(surfaceTransform[0], surfaceTransform[1], surfaceTransform[2]);
    const VROVector3f yAxis(surfaceTransform[4], surfaceTransform[5], surfaceTransform[6]);
    const VROVector3f origin(surfaceTransform[12], surfaceTransform[13], surfaceTransform[14]);
    const VROVector3f offset = worldLocation - origin;
    const double xx = xAxis.dot(xAxis);
    const double xy = xAxis.dot(yAxis);
    const double yy = yAxis.dot(yAxis);
    const double determinant = xx * yy - xy * xy;
    if (!(determinant > 0.0)) {
        return false;
    }
    const double alongX = offset.dot(xAxis);
    const double alongY = offset.dot(yAxis);
    const float localX = float((alongX * yy - alongY * xy) / determinant);
    const float localY = float((alongY * xx - alongX * xy) / determinant);

    // VROSurface puts (u0, v0) at its top left and (u1, v1) at its bottom right,
    // around its x, y centre. Row 0 of the texture is the top of the artboard.
    const float s = (localX - surface.getX()) / width + 0.5f;
    const float t = 0.5f - (localY - surface.getY()) / height;
    const float x = (surface.getU0() + s * (surface.getU1() - surface.getU0())) * getWidth();
    const float y = (surface.getV0() + t * (surface.getV1() - surface.getV0())) * getHeight();
    if (!std::isfinite(x) || !std::isfinite(y)) {
        return false;
    }
    *outXPx = x;
    *outYPx = y;
    return true;
}

bool VRORiveContent::getPointerPosition(const VROHitTestResult &hit,
                                        float *outXPx, float *outYPx) const {
    const std::shared_ptr<VRONode> node = hit.getNode();
    if (!node) {
        return false;
    }
    const std::shared_ptr<VROSurface> surface =
        std::dynamic_pointer_cast<VROSurface>(node->getGeometry());
    if (!surface) {
        return false;
    }
    return getPointerPosition(hit.getLocation(), node->getWorldTransform(), *surface,
                              outXPx, outYPx);
}
