//
//  VRORestPoseTest.mm
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
// Drives the production VRONode rest pose on the host: capture, an animation's worth of
// changes, reset. The node, skeleton, bone, skinner and morpher are the shipping .cpp files;
// run it with scripts/run-rest-pose-test.sh.
#include <cstdio>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "VRONode.h"
#include "VROGeometry.h"
#include "VROGeometrySource.h"
#include "VROData.h"
#include "VROMaterial.h"
#include "VROMorpher.h"
#include "VROSkeleton.h"
#include "VROSkinner.h"
#include "VROBone.h"
#include "VROThreadRestricted.h"

static bool near(float a, float b) { return fabsf(a - b) < 1e-4f; }
static bool near(VROVector3f a, VROVector3f b) { return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z); }
static bool near(VROMatrix4f a, VROMatrix4f b) {
    for (int i = 0; i < 16; i++) {
        if (!near(a[i], b[i])) return false;
    }
    return true;
}

static std::shared_ptr<VROGeometrySource> vertexSource(VROGeometrySourceSemantic semantic, float offset) {
    std::vector<float> v = { offset, 0, 0,  offset, 1, 0,  offset + 1, 0, 0 };
    std::shared_ptr<VROData> data = std::make_shared<VROData>((void *) v.data(), (int) (v.size() * sizeof(float)));
    return std::make_shared<VROGeometrySource>(data, semantic, 3, true, 3, sizeof(float), 0, 3 * sizeof(float));
}

int main() {
    // Run as the rendering thread: thread checks pass, and with no transaction open every
    // setter applies at once, as an animation's frame does.
    VROThreadRestricted::setThread(VROThreadName::Renderer);

    int fails = 0;
    auto check = [&](const char *name, bool ok) {
        printf("  %-60s %s\n", name, ok ? "OK" : "FAIL");
        if (!ok) fails++;
    };

    printf("VRONode rest pose\n\n");

    // A model: root -> joint -> mesh, captured as a loader captures it, and one child
    // that is not part of the model (mounted later, never captured).
    std::shared_ptr<VRONode> component = std::make_shared<VRONode>();
    std::shared_ptr<VRONode> joint = std::make_shared<VRONode>();
    std::shared_ptr<VRONode> mesh = std::make_shared<VRONode>();
    std::shared_ptr<VRONode> foreign = std::make_shared<VRONode>();

    joint->setPosition({ 0, 1, 0 });
    joint->setRotation(VROQuaternion(0, 0, 0, 1));
    joint->setScale({ 1, 1, 1 });
    mesh->setPosition({ 0, 0.5f, 0 });

    // Skinned, morphed geometry on the mesh node.
    VROMatrix4f identity;
    std::vector<std::shared_ptr<VROBone>> bones = {
        std::make_shared<VROBone>(0, -1, "hip", identity, identity),
        std::make_shared<VROBone>(1, 0, "knee", identity, identity),
    };
    std::shared_ptr<VROSkeleton> skeleton = std::make_shared<VROSkeleton>(bones);
    std::shared_ptr<VROSkinner> skinner = std::make_shared<VROSkinner>(skeleton, identity,
                                                                       std::vector<VROMatrix4f> { identity, identity },
                                                                       nullptr, nullptr);
    std::shared_ptr<VROGeometry> geometry = std::make_shared<VROGeometry>();
    geometry->setSkinner(skinner);

    std::vector<std::shared_ptr<VROGeometrySource>> base = { vertexSource(VROGeometrySourceSemantic::Vertex, 0) };
    std::shared_ptr<VROMorpher> morpher = std::make_shared<VROMorpher>(base, nullptr);
    morpher->setComputeLocation(VROMorpher::ComputeLocation::CPU);
    morpher->addTarget({ vertexSource(VROGeometrySourceSemantic::Vertex, 1) }, "smile", 0.0f);
    morpher->addTarget({ vertexSource(VROGeometrySourceSemantic::Vertex, 2) }, "blink", 0.0f);
    geometry->setMorphers({ { 0, morpher } });
    mesh->setGeometry(geometry);

    joint->addChildNode(mesh);
    joint->captureRestPose(true);
    component->addChildNode(joint);
    component->addChildNode(foreign);

    // The app's own morph weight is part of the rest pose.
    morpher->setWeightForTarget("smile", 0.25f, true);

    // ── An animation's worth of changes, the way the keyframe and skeletal paths make them ──
    VROMatrix4f bent;
    bent.rotateX(1.0f);
    bones[1]->setTransform(bent, VROBoneTransformType::Legacy);
    joint->setPosition({ 2, 3, 4 });
    joint->setRotation(VROQuaternion(0.5f, 0.5f, 0.5f, 0.5f));
    joint->setScale({ 2, 2, 2 });
    mesh->setPosition({ 1, 1, 1 });
    morpher->setWeightForTarget("smile", 0.9f, false);
    morpher->setWeightForTarget("blink", 1.0f, false);
    foreign->setPosition({ 7, 7, 7 });
    component->setPosition({ 5, 0, 0 });

    component->resetToRestPose();

    check("joint position back to its loaded value", near(joint->getPosition(), { 0, 1, 0 }));
    check("joint rotation back to its loaded value", near(joint->getRotation().toEuler(), { 0, 0, 0 }));
    check("joint scale back to its loaded value", near(joint->getScale(), { 1, 1, 1 }));
    check("mesh (grandchild) position back", near(mesh->getPosition(), { 0, 0.5f, 0 }));
    check("bone back to bind pose (identity)", near(bones[1]->getTransform(), identity));
    check("bone type back to Legacy", bones[1]->getTransformType() == VROBoneTransformType::Legacy);
    check("clip-driven morph weight back to rest", near(morpher->getWeightForTarget("blink"), 0.0f));
    check("app-set morph weight kept as rest", near(morpher->getWeightForTarget("smile"), 0.25f));
    check("child without a rest pose left alone", near(foreign->getPosition(), { 7, 7, 7 }));
    check("uncaptured node itself not moved", near(component->getPosition(), { 5, 0, 0 }));

    // ── The component's own transform, captured before a clip, cleared after ──
    component->setPosition({ 1, 0, 0 });
    component->setRotationEuler({ 0, 0, 0 });
    component->captureRestPose(false);
    component->setPosition({ 1, 2, 0 });
    component->setRotationEuler({ 0, 1.5f, 0 });
    component->resetToRestPose();
    check("captured node position restored", near(component->getPosition(), { 1, 0, 0 }));
    check("captured node euler restored", near(component->getRotationEuler(), { 0, 0, 0 }));
    check("non-recursive capture did not recapture the foreign child", !foreign->hasRestPose());

    component->clearRestPose();
    component->setPosition({ 3, 0, 0 });
    component->resetToRestPose();
    check("cleared rest pose: node keeps its position", near(component->getPosition(), { 3, 0, 0 }));
    check("cleared rest pose: model still resets", near(joint->getPosition(), { 0, 1, 0 }));

    // ── A skeleton posed at load (FBX) rests in that pose, not in identity ──
    VROMatrix4f loadedPose;
    loadedPose.translate(0, 0.2f, 0);
    bones[0]->setTransform(loadedPose, VROBoneTransformType::Concatenated);
    mesh->captureRestPose(false);
    bones[0]->setTransform(bent, VROBoneTransformType::Legacy);
    component->resetToRestPose();
    check("captured skeleton pose restored", near(bones[0]->getTransform(), loadedPose));
    check("captured bone type restored", bones[0]->getTransformType() == VROBoneTransformType::Concatenated);

    // ── Reset with nothing changed is a no-op ──
    component->resetToRestPose();
    check("second reset leaves the joint where it is", near(joint->getPosition(), { 0, 1, 0 }));

    printf("\n%s  (%d failures)\n", fails == 0 ? "ALL GREEN" : "FAILURES", fails);
    return fails == 0 ? 0 : 1;
}
