//
//  VROARWorldMesh.cpp
//  ViroRenderer
//
//  Copyright © 2024 Viro Media. All rights reserved.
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

#include "VROARWorldMesh.h"
#include "VROARDepthMesh.h"
#include "VROMeshSimplifier.h"
#include "VROARFrame.h"
#include "VROARCamera.h"
#include "VROPhysicsWorld.h"
#include "VROPhysicsShape.h"
#include "VROPencil.h"
#include "VROPolyline.h"
#include "VROLog.h"
#include "VROPlatformUtil.h"
#include "VROScene.h"
#include "VROPortal.h"
#include "VRONode.h"
#include "VROGeometry.h"
#include "VROGeometrySource.h"
#include "VROGeometryElement.h"
#include "VROMaterial.h"
#include "VROShapeUtils.h"
#include "VROData.h"
#include <btBulletDynamicsCommon.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdint>

void BulletRigidBodyDeleter::operator()(btRigidBody *body) const {
    if (!body) return;
    auto pw = physicsWorld.lock();
    if (pw) pw->removeRigidBody(body);
    delete body;
}

static const double kUnusedPhysicsIntervalMs = 1000.0;

static VROWorldMeshSource sourceFromMeshTag(const std::string& tag) {
    if (tag == "lidar")     return VROWorldMeshSource::LiDAR;
    if (tag == "depth")     return VROWorldMeshSource::Depth;
    if (tag == "monocular") return VROWorldMeshSource::Monocular;
    if (tag == "plane")     return VROWorldMeshSource::Plane;
    return VROWorldMeshSource::Unknown;
}

const char *VROWorldMeshSourceToString(VROWorldMeshSource source) {
    switch (source) {
        case VROWorldMeshSource::LiDAR:     return "lidar";
        case VROWorldMeshSource::Depth:     return "depth";
        case VROWorldMeshSource::Monocular: return "monocular";
        case VROWorldMeshSource::Plane:     return "plane";
        case VROWorldMeshSource::Unknown:   break;
    }
    return "unknown";
}

VROARWorldMesh::VROARWorldMesh(std::shared_ptr<VROPhysicsWorld> physicsWorld)
    : _physicsWorld(physicsWorld) {
}

VROARWorldMesh::~VROARWorldMesh() {
    removeFromPhysicsWorld();
}

void VROARWorldMesh::setConfig(const VROWorldMeshConfig& config) {
    // The volume is built with the voxel size and block budget in force at its first frame. A room
    // fused at one resolution cannot be carried into another, so a change to either starts a new
    // one, on the next fused frame, at the new values. Silently keeping the old volume made both
    // settings dead after the first frame.
    const bool volumeChanged = config.voxelSize != _config.voxelSize
                            || config.maxMemoryMB != _config.maxMemoryMB;
    if (config.debugDrawMaxEdges != _config.debugDrawMaxEdges
        || config.debugDrawCellSize != _config.debugDrawCellSize) {
        _wireframeClusterSize = 0.0f;
    }
    _config = config;
    if (volumeChanged) {
        bool hadVolume;
        {
            std::lock_guard<std::mutex> lock(_volumeMutex);
            hadVolume = (bool)_volume;
        }
        if (hadVolume) {
            resetAccumulation();
            std::lock_guard<std::mutex> lock(_volumeMutex);
            _volume.reset();
        }
    }

    // Update physics properties on existing rigid body
    if (_rigidBody) {
        _rigidBody->setFriction(_config.friction);
        _rigidBody->setRestitution(_config.restitution);
    }
}

void VROARWorldMesh::setEnabled(bool enabled) {
    if (_enabled == enabled) {
        return;
    }
    _enabled = enabled;

    if (_enabled) {
        // If we have a mesh, add it to the physics world
        if (_currentMesh && _currentMesh->isValid() && _rigidBody) {
            addToPhysicsWorld();
        }
    } else {
        // Remove from physics world when disabled
        removeFromPhysicsWorld();
    }

    pinfo("VROARWorldMesh: %s", _enabled ? "enabled" : "disabled");
}

void VROARWorldMesh::updateFromFrame(const std::unique_ptr<VROARFrame>& frame) {
    if (!_enabled || !frame) {
        return;
    }

    updatePhysicsBody();

    // Check if it's time for an update
    if (!shouldUpdate()) {
        return;
    }

    // Source priority:
    //  1. ARMeshAnchor  — persistent, LiDAR iOS 13.4+
    //  2. depth map     — LiDAR depth image or monocular
    //  3. plane anchors — non-LiDAR / non-Depth-API fallback
    std::shared_ptr<VROARDepthMesh> mesh = frame->generateMeshAnchorMesh();

    if (!mesh || !mesh->isValid()) {
        if (frame->hasDepthData()) {
            if (fuseDepthMap(frame)) {
                _lastUpdateTimeMs = getCurrentTimeMs();
                return;
            }
            mesh = frame->generateDepthMesh(_config.stride, _config.minConfidence, _config.maxDepth);
        }
    }

    if (!mesh || !mesh->isValid()) {
        // Depth is not continuous on every device. ARCore's motion-stereo estimate drops out for a
        // frame at a time — measured on a Xiaomi 24117RN76L, several times a second — and on those
        // frames the plane fallback is the only source left. Replacing a room that is already fused
        // with a handful of plane polygons made the published mesh flicker between the two: 90,532
        // vertices one frame and 41 the next, with the physics body and getWorldMeshStats()
        // following it down, and a VPS Lite snapshot taken in one of those gaps uploading the
        // polygons instead of the room. The volume still holds the room, so keep publishing it and
        // wait for depth to come back. resetWorldMesh() is how an app starts over.
        if (_lastMeshWasAccumulated) {
            _lastUpdateTimeMs = getCurrentTimeMs();
            return;
        }

        mesh = frame->generatePlaneMesh();
        // Falling back to plane anchors is a different product: flat polygons where the app asked
        // for a surface. It used to happen silently, so an app could not tell the two apart.
        if (mesh && mesh->isValid() && _lastReportedSource != VROWorldMeshSource::Plane) {
            pinfo("VROARWorldMesh: no mesh anchors and no depth image; falling back to AR plane "
                  "anchors. getWorldMeshStats().source reports \"plane\".");
        }
    }

    if (mesh && mesh->isValid()) {
        VROWorldMeshSource source = sourceFromMeshTag(mesh->getSource());
        noteSource(source);

        const VROVector3f cameraPosition = frame->getCamera() ? frame->getCamera()->getPosition() : VROVector3f();
        if (shouldFuse(source) && fuseFrame(frame, mesh->getSource(), [mesh, cameraPosition](VROTSDFVolume &volume) {
                volume.integrate(mesh->getVertices(), mesh->getConfidences(), cameraPosition);
            })) {
            // The fused surface replaces this frame's on the next pass, from the background task.
            _lastUpdateTimeMs = getCurrentTimeMs();
            return;
        }

        // Mesh anchors are accumulated too — ARKit does it, which is exactly why shouldFuse()
        // leaves them alone. The app is asking whether the mesh covers more than the current view,
        // not which code fused it, so reporting false here told an iPhone with LiDAR that its
        // working, persistent mesh was single-frame.
        _lastMeshWasAccumulated = (source == VROWorldMeshSource::LiDAR);
        applyMeshToPhysics(mesh);
        notifySubscribers(mesh);
    } else if (isMeshStale()) {
        pinfo("VROARWorldMesh: no mesh source available, mesh is stale");
    }

    _lastUpdateTimeMs = getCurrentTimeMs();
}

void VROARWorldMesh::forceUpdate(const std::unique_ptr<VROARFrame>& frame) {
    if (!_enabled || !frame) {
        return;
    }

    std::shared_ptr<VROARDepthMesh> mesh = frame->generateMeshAnchorMesh();

    if (!mesh || !mesh->isValid()) {
        if (frame->hasDepthData()) {
            mesh = frame->generateDepthMesh(_config.stride, _config.minConfidence, _config.maxDepth);
        }
    }

    if (!mesh || !mesh->isValid()) {
        mesh = frame->generatePlaneMesh();
    }

    if (mesh && mesh->isValid()) {
        _lastDepthTimeMs = getCurrentTimeMs();
        _lastUpdateTimeMs = getCurrentTimeMs();
        applyMeshToPhysics(mesh);
        notifySubscribers(mesh);
    }
}

void VROARWorldMesh::setCurrentMesh(std::shared_ptr<VROARDepthMesh> mesh) {
    std::lock_guard<std::mutex> lock(_currentMeshMutex);
    _currentMesh = std::move(mesh);
}

void VROARWorldMesh::applyMeshToPhysics(std::shared_ptr<VROARDepthMesh> mesh) {
    setCurrentMesh(mesh);

    pinfo("VROARWorldMesh: updated mesh with %d vertices, %d triangles",
          mesh->getVertexCount(), mesh->getTriangleCount());
    updatePhysicsBody();
}

void VROARWorldMesh::updatePhysicsBody() {
    const std::shared_ptr<VROARDepthMesh> mesh = _currentMesh;
    if (_physicsBuildInFlight || !mesh || !mesh->isValid() || _physicsSource == mesh) return;

    // With nothing in the scene to hit it, a body that is a second old will do: it only has to be
    // there when something is added.
    const double now = getCurrentTimeMs();
    std::shared_ptr<VROPhysicsWorld> physicsWorld = _physicsWorld.lock();
    const bool unused = !physicsWorld || !physicsWorld->hasPhysicsBodies();
    if (unused && _physicsSource && now - _lastPhysicsBuildMs < kUnusedPhysicsIntervalMs) return;
    _physicsBuildInFlight = true;
    _physicsSource = mesh;
    _lastPhysicsBuildMs = now;

    // The old body stays in the world until its replacement is built, so nothing resting on it
    // falls in between.
    const uint64_t physicsGeneration = _physicsGeneration;

    // ── Async BVH construction ────────────────────────────────────────────────
    // btBvhTriangleMeshShape construction is O(n log n) and can take 200–400 ms
    // for dense LiDAR meshes, blocking the render thread and causing ARKit to
    // back up retaining ARFrames. Simplify and build on a background thread; marshal only
    // the rigid-body creation and physics-world insertion back to render thread.
    std::weak_ptr<VROARWorldMesh> weakSelf = shared_from_this();
    float cellSize    = _config.physicsCellSize;
    int maxTriangles  = _config.physicsMaxTriangles;
    float friction    = _config.friction;
    float restitution = _config.restitution;
    std::weak_ptr<VROPhysicsWorld> weakPhysicsWorld = _physicsWorld;

    VROPlatformDispatchAsyncBackground([weakSelf, mesh, cellSize, maxTriangles, physicsGeneration,
                                        friction, restitution, weakPhysicsWorld]() {
        // Simplify for physics. Vertex clustering (gap-free) takes priority over stride decimation.
        std::shared_ptr<VROARDepthMesh> physicsMesh = mesh;
        if (cellSize > 0.0f) {
            auto clustered = clusterMesh(mesh, cellSize);
            if (clustered && clustered->getTriangleCount() > 0) {
                physicsMesh = clustered;
            }
            // If clustering collapsed all triangles (e.g. dense ARCore depth grid with
            // vertices closer than cellSize), fall through to the original mesh so
            // physics still gets a shape. Stride decimation applies below if configured.
        }
        if (maxTriangles > 0 && mesh->getTriangleCount() > maxTriangles) {
            physicsMesh = decimateMesh(mesh, maxTriangles);
            pinfo("VROARWorldMesh: decimated physics mesh from %d to %d triangles",
                  mesh->getTriangleCount(), physicsMesh->getTriangleCount());
        }

        auto shape = std::make_shared<VROPhysicsShape>(physicsMesh->getVertices(),
                                                       physicsMesh->getIndices());
        if (!shape->getBulletShape()) {
            pwarn("VROARWorldMesh: failed to create physics shape (background)");
            shape = nullptr;
        }

        // Marshal rigid-body creation + physics-world insertion back to render thread.
        VROPlatformDispatchAsyncRenderer([weakSelf, mesh, shape, friction, restitution,
                                          weakPhysicsWorld, physicsGeneration]() {
            auto self = weakSelf.lock();
            if (!self) return;
            self->_physicsBuildInFlight = false;
            // Abort if the world mesh was disabled, or if a reset or a disable tore the body down
            // since this build started: installing it now would bring back a room the app cleared.
            if (!shape || !self->_enabled || self->_physicsGeneration != physicsGeneration) return;

            self->removeFromPhysicsWorld();
            self->_physicsSource = mesh;
            self->_physicsShape = shape;

            btTransform transform;
            transform.setIdentity();
            self->_motionState = std::unique_ptr<btDefaultMotionState>(
                new btDefaultMotionState(transform));

            btRigidBody::btRigidBodyConstructionInfo rbInfo(
                0.0f, self->_motionState.get(),
                shape->getBulletShape(), btVector3(0, 0, 0));

            self->_rigidBody = std::unique_ptr<btRigidBody, BulletRigidBodyDeleter>(
                new btRigidBody(rbInfo), BulletRigidBodyDeleter{weakPhysicsWorld});
            self->_rigidBody->setFriction(friction);
            self->_rigidBody->setRestitution(restitution);
            self->_rigidBody->setCollisionFlags(
                self->_rigidBody->getCollisionFlags() | btCollisionObject::CF_STATIC_OBJECT);

            // Make the body nameable from the physics world. There is no VROPhysicsBody here, so
            // the user index says what this is and the user pointer carries the tag to report;
            // VROPhysicsWorld::computeCollisions checks the index before reading either. The
            // string is owned by _config, which outlives the body it is attached to.
            self->_rigidBody->setUserIndex(kVROPhysicsUserIndexWorldMesh);
            self->_rigidBody->setUserPointer(&self->_config.collisionTag);

            self->addToPhysicsWorld();
        });
    });
}

void VROARWorldMesh::addToPhysicsWorld() {
    if (!_rigidBody) {
        pinfo("VROARWorldMesh::addToPhysicsWorld - no rigid body");
        return;
    }
    if (_isAddedToPhysicsWorld) {
        return;  // already in world — removeFromPhysicsWorld() must be called first
    }

    std::shared_ptr<VROPhysicsWorld> physicsWorld = _physicsWorld.lock();
    if (physicsWorld) {
        physicsWorld->addRigidBody(_rigidBody.get());
        _isAddedToPhysicsWorld = true;
        pinfo("VROARWorldMesh::addToPhysicsWorld - added rigid body to physics world");
    } else {
        pwarn("VROARWorldMesh::addToPhysicsWorld - physics world is null!");
    }
}

void VROARWorldMesh::removeFromPhysicsWorld() {
    ++_physicsGeneration;
    _isAddedToPhysicsWorld = false;
    // BulletRigidBodyDeleter removes the body from the world before deleting it.
    _rigidBody.reset();
    _motionState.reset();
    _physicsShape = nullptr;
    _physicsSource = nullptr;
}

bool VROARWorldMesh::shouldFuse(VROWorldMeshSource source) const {
    // Mesh anchors already persist: ARKit fuses them, and re-fusing its output would only blur it.
    // Plane polygons are not samples of a surface, so there is nothing to average.
    return _config.accumulate
        && (source == VROWorldMeshSource::Depth || source == VROWorldMeshSource::Monocular);
}

void VROARWorldMesh::noteSource(VROWorldMeshSource source) {
    if (source != _lastReportedSource) {
        pinfo("VROARWorldMesh: mesh source is now \"%s\"", VROWorldMeshSourceToString(source));
        _lastReportedSource = source;
    }
    _lastDepthTimeMs = getCurrentTimeMs();
}

bool VROARWorldMesh::fuseDepthMap(const std::unique_ptr<VROARFrame> &frame) {
    if (!_config.accumulate) return false;

    auto map = std::make_shared<VROARDepthMap>();
    // No intrinsics for an estimated map, whose image is a crop of the camera's.
    if (!frame->getDepthMap(map.get()) || map->source != "arcore" || map->fx <= 0.0f) return false;

    // Until there is a room, an image with nothing in range leaves the mesh to the plane anchors.
    const float maxDepth = _config.maxDepth;
    if (!_lastMeshWasAccumulated
        && std::none_of(map->depth.begin(), map->depth.end(),
                        [maxDepth](float depth) { return depth > 0.0f && depth <= maxDepth; })) return false;
    if (!fuseFrame(frame, "depth", [map, maxDepth](VROTSDFVolume &volume) {
            volume.integrate(*map, maxDepth);
        })) return false;

    noteSource(VROWorldMeshSource::Depth);
    return true;
}

bool VROARWorldMesh::fuseFrame(const std::unique_ptr<VROARFrame> &frame, const std::string &sourceTag,
                               std::function<void(VROTSDFVolume &)> integrate) {
    if (!frame) return false;

    std::shared_ptr<VROARCamera> camera = frame->getCamera();
    if (!camera) return false;

    // Integrating across a relocalisation drags the old room onto the new origin. ARCore reports
    // Limited while it recovers, so wait for Normal rather than smearing the volume.
    //
    // Reported as handled, not as a fall-through: returning false would send the caller down the
    // single-frame path, which replaces the whole accumulated room with this one view — the very
    // thing the gate exists to prevent. The room already fused stays on screen until tracking
    // recovers, which is also what the wearer expects to see.
    if (camera->getTrackingState() != VROARTrackingState::Normal) {
        return _lastMeshWasAccumulated;
    }

    // One fusion at a time. The work outlasts the update interval on a large room, and queueing a
    // second pass behind it would only build a backlog of stale frames.
    bool expected = false;
    if (!_fusionInFlight.compare_exchange_strong(expected, true)) {
        return true;   // handled: this frame is dropped on purpose, not fallen through
    }

    // Read here, on the render thread that writes them: the background task must not read
    // _config while setConfig() may be assigning it.
    const float voxelSize = _config.voxelSize;
    const int maxMemoryMB = _config.maxMemoryMB;
    // A reset between here and the integration below must also drop this frame: it belongs to the
    // room being cleared, not to the next scan.
    const uint64_t capturedGeneration = _fusionGeneration.load();

    std::weak_ptr<VROARWorldMesh> weakSelf = shared_from_this();
    VROPlatformDispatchAsyncBackground([weakSelf, sourceTag, integrate, voxelSize,
                                        maxMemoryMB, capturedGeneration]() {
        std::shared_ptr<VROARWorldMesh> self = weakSelf.lock();
        if (!self) return;

        std::vector<VROVector3f> vertices;
        std::vector<float> outConfidences;
        std::vector<int> indices;
        // Read inside the same lock as the extraction, so it describes the volume these vertices
        // actually came from. A reset that lands afterwards changes it, and the render-thread
        // continuation below drops this surface instead of restoring the cleared room.
        uint64_t generation;
        {
            std::lock_guard<std::mutex> lock(self->_volumeMutex);
            if (self->_fusionGeneration.load() != capturedGeneration) {
                self->_fusionInFlight = false;
                return;
            }
            if (!self->_volume) {
                const size_t blockBytes = VROTSDFVolume::getBytesPerBlock();
                const size_t maxBlocks =
                    std::max<size_t>(1, ((size_t)std::max(1, maxMemoryMB) << 20) / blockBytes);
                self->_volume.reset(new VROTSDFVolume(voxelSize, voxelSize * 3.0f, maxBlocks));
            }
            integrate(*self->_volume);
            if (self->_volume->consumeDirty()) {
                self->_volume->extractSurface(&vertices, &outConfidences, &indices);
            }
            generation = self->_fusionGeneration.load();
        }

        if (vertices.empty() || indices.empty()) {
            self->_fusionInFlight = false;
            return;
        }

        // The fused surface keeps the tag of what it was fused from, so getWorldMeshStats().source
        // says "monocular" for estimated depth instead of claiming a depth sensor.
        auto fused = std::make_shared<VROARDepthMesh>(std::move(vertices), std::move(indices),
                                                      std::move(outConfidences), sourceTag);

        VROPlatformDispatchAsyncRenderer([weakSelf, fused, generation]() {
            std::shared_ptr<VROARWorldMesh> self = weakSelf.lock();
            if (!self) return;
            if (self->_fusionGeneration.load() != generation) {
                // Reset while this was in flight. These vertices describe the room the app just
                // cleared, so they go nowhere.
                self->_fusionInFlight = false;
                return;
            }
            if (fused->isValid()) {
                self->_lastMeshWasAccumulated = true;
                self->applyMeshToPhysics(fused);
                self->notifySubscribers(fused);
            }
            self->_fusionInFlight = false;
        });
    });

    return true;
}

void VROARWorldMesh::resetAccumulation() {
    {
        std::lock_guard<std::mutex> lock(_volumeMutex);
        if (_volume) _volume->reset();
        ++_fusionGeneration;
    }

    // Emptying the volume is only half of a reset. _currentMesh still holds the room fused out of
    // it, and that is what getStats() reports, what the physics body collides with, and — the one
    // that matters — what serializeCurrentMesh() uploads. Leaving it behind meant a snapshot taken
    // after a reset attached the *previous* room to the cloud anchor.
    removeFromPhysicsWorld();
    setCurrentMesh(nullptr);
    _wireframe = nullptr;
    _wireframeSource = nullptr;
    _wireframeClusterSize = 0.0f;
    _lastMeshWasAccumulated = false;

    // Say so now rather than letting the app read the old counts until the next frame lands. The
    // subscriber callbacks take a mesh and there is none, so only the stats callback fires.
    if (_updateCallback) {
        _updateCallback(getStats());
    }
}

VROWorldMeshStats VROARWorldMesh::getStats() const {
    VROWorldMeshStats stats;

    if (_currentMesh && _currentMesh->isValid()) {
        stats.vertexCount = _currentMesh->getVertexCount();
        stats.triangleCount = _currentMesh->getTriangleCount();
        stats.averageConfidence = _currentMesh->getAverageConfidence();
        stats.source = sourceFromMeshTag(_currentMesh->getSource());
        stats.accumulated = _lastMeshWasAccumulated;
    }

    stats.lastUpdateTimeMs = _lastUpdateTimeMs;
    stats.isStale = isMeshStale();

    return stats;
}

double VROARWorldMesh::getCurrentTimeMs() const {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()
    );
}

bool VROARWorldMesh::shouldUpdate() const {
    double currentTime = getCurrentTimeMs();
    return (currentTime - _lastUpdateTimeMs) >= _config.updateIntervalMs;
}

bool VROARWorldMesh::isMeshStale() const {
    if (_lastDepthTimeMs == 0) {
        return false;  // Never had depth data, not "stale"
    }
    double currentTime = getCurrentTimeMs();
    return (currentTime - _lastDepthTimeMs) > _config.meshPersistenceMs;
}

VROWorldMeshSubscriberId VROARWorldMesh::subscribe(VROWorldMeshSubscriberCallback callback,
                                                    VROWorldMeshSubscriberOptions options) {
    std::lock_guard<std::mutex> lock(_subscriberMutex);
    VROWorldMeshSubscriberId id = _nextSubscriberId++;
    _subscribers[id] = { std::move(callback), options };
    return id;
}

void VROARWorldMesh::unsubscribe(VROWorldMeshSubscriberId id) {
    std::lock_guard<std::mutex> lock(_subscriberMutex);
    _subscribers.erase(id);
}

std::shared_ptr<VROARDepthMesh> VROARWorldMesh::decimateMesh(
    std::shared_ptr<VROARDepthMesh> mesh, int maxTriangles)
{
    int totalTriangles = mesh->getTriangleCount();
    if (totalTriangles <= maxTriangles) {
        return mesh;
    }

    const std::vector<int>& srcIndices = mesh->getIndices();
    int stride = totalTriangles / maxTriangles;

    std::vector<int> newIndices;
    newIndices.reserve((size_t)maxTriangles * 3);

    for (int t = 0; t < totalTriangles && (int)(newIndices.size() / 3) < maxTriangles; t += stride) {
        newIndices.push_back(srcIndices[t * 3 + 0]);
        newIndices.push_back(srcIndices[t * 3 + 1]);
        newIndices.push_back(srcIndices[t * 3 + 2]);
    }

    return std::make_shared<VROARDepthMesh>(
        mesh->getVertices(),
        std::move(newIndices),
        mesh->getConfidences(),
        mesh->getSource()
    );
}

namespace {
    /*
     An open-addressed map from a grid cell to an index. A room has tens of thousands of cells, and
     std::unordered_map allocates for each one.
     */
    class CellIndex {
    public:
        explicit CellIndex(size_t maxCells) {
            while (((size_t)1 << _bits) < maxCells * 2) ++_bits;
            // A copy, since pair takes a reference and before C++17 kEmpty has no definition to refer to.
            _slots.assign((size_t)1 << _bits, { uint64_t(kEmpty), 0 });
        }
        /* The index stored for the cell, after storing `index` if it had none. */
        int findOrInsert(uint64_t cell, int index) {
            size_t slot = (size_t)((cell * 0x9E3779B97F4A7C15ull) >> (64 - _bits));
            while (_slots[slot].first != cell) {
                if (_slots[slot].first == kEmpty) {
                    _slots[slot] = { cell, index };
                    break;
                }
                slot = (slot + 1) & (_slots.size() - 1);
            }
            return _slots[slot].second;
        }
    private:
        static constexpr uint64_t kEmpty = ~0ull;    // a cell key uses 60 bits
        int _bits = 4;
        std::vector<std::pair<uint64_t, int>> _slots;
    };
}

std::shared_ptr<VROARDepthMesh> VROARWorldMesh::clusterMesh(
    std::shared_ptr<VROARDepthMesh> mesh, float cellSize)
{
    if (cellSize <= 0.0f) return mesh;

    const std::vector<VROVector3f>& verts = mesh->getVertices();
    const std::vector<int>&         idxs  = mesh->getIndices();
    if (verts.empty() || idxs.empty()) return mesh;

    // Map each vertex to its grid cell; keep one representative per cell. The grid is fixed in the
    // world and the representative is the vertex nearest the middle of its cell, so a part of the
    // mesh that did not change gives the same triangles whatever was added elsewhere.
    // Encode (ix, iy, iz) into a 64-bit key (max grid 2^20 per axis ≈ 1km at 1mm cells).
    CellIndex cellToRep(verts.size());

    std::vector<VROVector3f> newVerts;
    newVerts.reserve(verts.size() / 4);
    std::vector<float> distances;   // of newVerts from the middle of their cells, squared
    distances.reserve(verts.size() / 4);

    std::vector<int> vertToRep(verts.size(), -1);

    for (int i = 0; i < (int)verts.size(); ++i) {
        const VROVector3f cell(verts[i].x / cellSize, verts[i].y / cellSize, verts[i].z / cellSize);
        const int ix = (int)std::floor(cell.x), iy = (int)std::floor(cell.y), iz = (int)std::floor(cell.z);
        const VROVector3f offset = cell.subtract(VROVector3f(ix + 0.5f, iy + 0.5f, iz + 0.5f));
        const float distance = offset.dot(offset);
        uint64_t key = ((uint64_t)(ix & 0xFFFFF) << 40)
                     | ((uint64_t)(iy & 0xFFFFF) << 20)
                     |  (uint64_t)(iz & 0xFFFFF);

        const int nextRep = (int)newVerts.size();
        const int rep = cellToRep.findOrInsert(key, nextRep);
        vertToRep[i] = rep;
        if (rep == nextRep) {
            newVerts.push_back(verts[i]);
            distances.push_back(distance);
        } else if (distance < distances[rep]) {
            newVerts[rep] = verts[i];
            distances[rep] = distance;
        }
    }

    // Rebuild index buffer; drop degenerate triangles (2+ verts in same cell).
    std::vector<int> newIdxs;
    newIdxs.reserve(idxs.size());

    for (int t = 0; t < (int)idxs.size(); t += 3) {
        int r0 = vertToRep[idxs[t]];
        int r1 = vertToRep[idxs[t + 1]];
        int r2 = vertToRep[idxs[t + 2]];
        if (r0 == r1 || r1 == r2 || r0 == r2) continue;
        newIdxs.push_back(r0);
        newIdxs.push_back(r1);
        newIdxs.push_back(r2);
    }

    pinfo("VROARWorldMesh: clustered mesh from %d to %d triangles (cellSize=%.2fm)",
          (int)(idxs.size() / 3), (int)(newIdxs.size() / 3), cellSize);

    return std::make_shared<VROARDepthMesh>(
        std::move(newVerts),
        std::move(newIdxs),
        std::vector<float>(),
        mesh->getSource()
    );
}

void VROARWorldMesh::notifySubscribers(std::shared_ptr<VROARDepthMesh> mesh) {
    VROWorldMeshStats stats = getStats();

    if (_updateCallback) {
        _updateCallback(stats);
    }

    if (_subscribers.empty()) {
        return;
    }

    VROWorldMeshUpdate update;
    update.mesh   = mesh;
    update.stats  = stats;
    update.source = sourceFromMeshTag(mesh->getSource());

    // Snapshot under lock, fire outside to avoid re-entrant deadlock
    decltype(_subscribers) snapshot;
    {
        std::lock_guard<std::mutex> lock(_subscriberMutex);
        snapshot = _subscribers;
    }
    for (auto& kv : snapshot) {
        const VROWorldMeshSubscriberOptions& opts = kv.second.second;
        if (opts.maxTriangles > 0 && mesh->getTriangleCount() > opts.maxTriangles) {
            VROWorldMeshUpdate decimatedUpdate = update;
            decimatedUpdate.mesh = decimateMesh(mesh, opts.maxTriangles);
            kv.second.first(decimatedUpdate);
        } else {
            kv.second.first(update);
        }
    }
}

namespace {
    /*
     Collects each edge of a triangle mesh once. Interior edges are shared by two triangles, so
     drawing per-triangle paints half of them twice; de-duplicating is what makes an edge budget
     mean what it says. Returns the count even when it overflows `budget`, so the caller can tell
     how far over it is. Edges come out as pairs of vertex indices.
     */
    size_t collectUniqueEdges(const std::vector<VROVector3f>& vertices,
                              const std::vector<int>& indices,
                              size_t budget,
                              std::vector<std::pair<int, int>> *out) {
        // The edges seen so far, as a linked list per lower vertex index: {higher index, next}. A
        // vertex has a handful, and walking them costs far less than hashing every edge.
        std::vector<int> firstEdge(vertices.size(), -1);
        std::vector<std::pair<int, int>> seen;
        seen.reserve(indices.size() / 2);

        for (size_t i = 0; i + 2 < indices.size(); i += 3) {
            const int tri[3] = { indices[i], indices[i + 1], indices[i + 2] };
            if (tri[0] < 0 || tri[0] >= (int)vertices.size() ||
                tri[1] < 0 || tri[1] >= (int)vertices.size() ||
                tri[2] < 0 || tri[2] >= (int)vertices.size()) {
                continue;
            }
            for (int e = 0; e < 3; ++e) {
                int a = tri[e];
                int b = tri[(e + 1) % 3];
                if (a == b) continue;                       // degenerate
                const int lo = std::min(a, b), hi = std::max(a, b);
                int edge = firstEdge[lo];
                while (edge >= 0 && seen[edge].first != hi) edge = seen[edge].second;
                if (edge >= 0) continue;                    // already drawn from the other triangle
                seen.emplace_back(hi, firstEdge[lo]);
                firstEdge[lo] = (int)seen.size() - 1;
                if (out && out->size() < budget) {
                    out->emplace_back(a, b);
                }
            }
        }
        return seen.size();
    }

    /*
     Builds the lines for debugDraw(). `clusterSize` is the cell size the last wireframe used, 0 for
     none, and is set to the one this used. It is kept while the lines fit the budget and fill half
     of it, because every line moves when it changes.
     */
    std::shared_ptr<const VROPolylineSegments> buildWireframe(
            const std::shared_ptr<VROARDepthMesh>& source, size_t budget, float cellSize, float *clusterSize) {
        std::shared_ptr<VROARDepthMesh> mesh = source;
        std::vector<std::pair<int, int>> edges;
        edges.reserve(budget);
        size_t total = 0;

        // Simplify by clustering rather than by dropping triangles. Stride decimation used to keep
        // every Nth triangle and discard its neighbours, so a LiDAR room came out as loose triangles
        // scattered in the air instead of a surface. Clustering keeps the surface connected.
        float size = std::max(cellSize, *clusterSize);
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (cellSize > 0.0f) {
                auto clustered = VROARWorldMesh::clusterMesh(source, size);
                mesh = clustered && clustered->getTriangleCount() > 0 ? clustered : source;
            }
            edges.clear();
            total = collectUniqueEdges(mesh->getVertices(), mesh->getIndices(), budget, &edges);
            const bool tooFew = attempt == 0 && size > cellSize && total < budget / 2;
            if (cellSize <= 0.0f || (total <= budget && !tooFew)) break;

            // Edge count falls roughly with the square of the cell size (edges scale with surface
            // area / cell²). Aim below the budget, so that the room can grow before the next change.
            size = std::max(cellSize, size * std::sqrt((float)total / (0.8f * budget)));
        }
        *clusterSize = size;

        if (total > edges.size()) {
            // Whatever is left is drawn in mesh order, which is contiguous, so the part that does show
            // reads as a surface rather than as specks.
            pinfo("VROARWorldMesh: wireframe capped at %d of %d edges (raise debugDrawMaxEdges or "
                  "debugDrawCellSize)", (int)edges.size(), (int)total);
        }
        if (edges.empty()) return nullptr;
        return std::make_shared<VROPolylineSegments>(mesh->getVertices(), edges);
    }
}

void VROARWorldMesh::rebuildDebugWireframe() {
    _wireframeInFlight = true;

    std::weak_ptr<VROARWorldMesh> weakSelf = shared_from_this();
    std::shared_ptr<VROARDepthMesh> mesh = _currentMesh;
    const size_t budget = (size_t)std::max(1, _config.debugDrawMaxEdges);
    const float cellSize = _config.debugDrawCellSize;
    const float lastClusterSize = _wireframeClusterSize;
    const uint64_t generation = _fusionGeneration.load();

    VROPlatformDispatchAsyncBackground([weakSelf, mesh, budget, cellSize, lastClusterSize, generation]() {
        float clusterSize = lastClusterSize;
        std::shared_ptr<const VROPolylineSegments> wireframe = buildWireframe(mesh, budget, cellSize, &clusterSize);

        VROPlatformDispatchAsyncRenderer([weakSelf, mesh, wireframe, clusterSize, generation]() {
            std::shared_ptr<VROARWorldMesh> self = weakSelf.lock();
            if (!self) return;
            self->_wireframeInFlight = false;
            // Reset while this was in flight: it shows the room the app just cleared.
            if (self->_fusionGeneration.load() != generation) return;
            self->_wireframe = wireframe;
            self->_wireframeClusterSize = clusterSize;
            self->_wireframeSource = mesh;
        });
    });
}

void VROARWorldMesh::debugDraw(std::shared_ptr<VROPencil> pencil) {
    if (!pencil || !_config.debugDrawEnabled || !_currentMesh || !_currentMesh->isValid()) {
        return;
    }

    if (_wireframeSource != _currentMesh && !_wireframeInFlight) {
        rebuildDebugWireframe();
    }

    pencil->setDepthTestEnabled(_config.debugDrawDepthTest);
    pencil->setBrushThickness(_config.debugDrawLineThickness);
    pencil->setBrushColor(_config.debugDrawColor);
    pencil->draw(_wireframe);
}

// ─── WS-C: mesh snapshot serialization ────────────────────────────────────────

namespace {
    constexpr uint8_t kMeshSnapshotMagic[4] = {'R', 'V', 'W', 'M'};
    constexpr uint8_t kMeshSnapshotVersion = 1;

    void appendU32(std::vector<uint8_t>& out, uint32_t v) {
        out.push_back((uint8_t)(v & 0xFF));
        out.push_back((uint8_t)((v >> 8) & 0xFF));
        out.push_back((uint8_t)((v >> 16) & 0xFF));
        out.push_back((uint8_t)((v >> 24) & 0xFF));
    }

    void appendFloat(std::vector<uint8_t>& out, float v) {
        uint32_t bits;
        memcpy(&bits, &v, sizeof(bits));
        appendU32(out, bits);
    }

    void appendI32(std::vector<uint8_t>& out, int32_t v) {
        uint32_t bits;
        memcpy(&bits, &v, sizeof(bits));
        appendU32(out, bits);
    }

    bool readU32(const std::vector<uint8_t>& in, size_t offset, uint32_t& out) {
        if (offset + 4 > in.size()) return false;
        out = (uint32_t)in[offset] | ((uint32_t)in[offset + 1] << 8) |
              ((uint32_t)in[offset + 2] << 16) | ((uint32_t)in[offset + 3] << 24);
        return true;
    }

    bool readFloat(const std::vector<uint8_t>& in, size_t offset, float& out) {
        uint32_t bits;
        if (!readU32(in, offset, bits)) return false;
        memcpy(&out, &bits, sizeof(out));
        return true;
    }

    bool readI32(const std::vector<uint8_t>& in, size_t offset, int32_t& out) {
        uint32_t bits;
        if (!readU32(in, offset, bits)) return false;
        memcpy(&out, &bits, sizeof(out));
        return true;
    }
}

std::vector<uint8_t> VROARWorldMesh::serializeMesh(std::shared_ptr<VROARDepthMesh> mesh,
                                                   const VROMatrix4f& locationTransform, float voxelSize) {
    if (!mesh || !mesh->isValid()) {
        return {};
    }
    const VROWorldMeshSource source = sourceFromMeshTag(mesh->getSource());
    if (source == VROWorldMeshSource::Depth || source == VROWorldMeshSource::Monocular) {
        mesh = simplifyMesh(*mesh, 0.5f * voxelSize);
    }

    const std::vector<VROVector3f>& vertices    = mesh->getVertices();
    const std::vector<float>&       confidences  = mesh->getConfidences();
    const std::vector<int>&         indices      = mesh->getIndices();

    const uint32_t vertexCount   = (uint32_t)vertices.size();
    const uint32_t triangleCount = (uint32_t)(indices.size() / 3);

    std::vector<uint8_t> out;
    out.reserve(13 + vertexCount * (3 * 4 + 4) + triangleCount * 3 * 4);

    out.insert(out.end(), kMeshSnapshotMagic, kMeshSnapshotMagic + 4);
    out.push_back(kMeshSnapshotVersion);
    appendU32(out, vertexCount);
    appendU32(out, triangleCount);

    // Store relative to locationTransform, not raw world space — see header
    // doc comment: a resolve on another device has an unrelated world origin.
    const VROMatrix4f worldToLocal = locationTransform.invert();
    for (const VROVector3f& v : vertices) {
        VROVector3f local = worldToLocal.multiply(v);
        appendFloat(out, local.x);
        appendFloat(out, local.y);
        appendFloat(out, local.z);
    }
    // confidences.size() should equal vertices.size(), but guard against any
    // mismatch rather than reading out of bounds.
    for (uint32_t i = 0; i < vertexCount; ++i) {
        appendFloat(out, i < confidences.size() ? confidences[i] : 1.0f);
    }
    for (uint32_t i = 0; i < triangleCount * 3; ++i) {
        appendI32(out, (int32_t)indices[i]);
    }

    return out;
}

std::shared_ptr<VROARDepthMesh> VROARWorldMesh::loadMeshSnapshot(const std::vector<uint8_t>& data,
                                                                  const VROMatrix4f& resolvedTransform) {
    if (data.size() < 13 ||
        data[0] != kMeshSnapshotMagic[0] || data[1] != kMeshSnapshotMagic[1] ||
        data[2] != kMeshSnapshotMagic[2] || data[3] != kMeshSnapshotMagic[3] ||
        data[4] != kMeshSnapshotVersion) {
        pwarn("VROARWorldMesh::loadMeshSnapshot: bad magic/version");
        return nullptr;
    }

    uint32_t vertexCount = 0, triangleCount = 0;
    if (!readU32(data, 5, vertexCount) || !readU32(data, 9, triangleCount)) {
        return nullptr;
    }

    size_t offset = 13;
    const size_t verticesBytes    = (size_t)vertexCount * 3 * 4;
    const size_t confidencesBytes = (size_t)vertexCount * 4;
    const size_t indicesBytes     = (size_t)triangleCount * 3 * 4;
    if (data.size() < offset + verticesBytes + confidencesBytes + indicesBytes) {
        pwarn("VROARWorldMesh::loadMeshSnapshot: truncated data");
        return nullptr;
    }

    std::vector<VROVector3f> vertices;
    vertices.reserve(vertexCount);
    for (uint32_t i = 0; i < vertexCount; ++i) {
        float x, y, z;
        readFloat(data, offset, x);      offset += 4;
        readFloat(data, offset, y);      offset += 4;
        readFloat(data, offset, z);      offset += 4;
        // Stored relative to the original host's locationTransform; bring it
        // into this session's world space via the resolved transform.
        vertices.push_back(resolvedTransform.multiply(VROVector3f(x, y, z)));
    }

    std::vector<float> confidences;
    confidences.reserve(vertexCount);
    for (uint32_t i = 0; i < vertexCount; ++i) {
        float c;
        readFloat(data, offset, c);      offset += 4;
        confidences.push_back(c);
    }

    std::vector<int> indices;
    indices.reserve((size_t)triangleCount * 3);
    for (uint32_t i = 0; i < triangleCount * 3; ++i) {
        int32_t idx;
        readI32(data, offset, idx);      offset += 4;
        indices.push_back(idx);
    }

    return std::make_shared<VROARDepthMesh>(std::move(vertices), std::move(indices),
                                             std::move(confidences), "snapshot");
}

// ─── WS-C: resolved (static) mesh attach — physics + visual occlusion ─────────

void VROARWorldMesh::attachResolvedMesh(std::shared_ptr<VROARDepthMesh> mesh,
                                         std::shared_ptr<VROScene> scene) {
    if (!mesh || !mesh->isValid()) {
        pwarn("VROARWorldMesh::attachResolvedMesh: invalid mesh, ignoring");
        return;
    }
    // applyMeshToPhysics()'s async physics-body creation silently aborts if
    // _enabled is false (see the render-thread callback above) — the world
    // mesh feature must be turned on for a resolved mesh to take physical
    // effect, same as the live mesh. Fail loudly here instead of a silent
    // no-op three threads deep.
    if (!_enabled) {
        pwarn("VROARWorldMesh::attachResolvedMesh: world mesh is disabled "
              "(call setEnabled(true) first) — ignoring resolved mesh");
        return;
    }

    // Physics: identical pipeline to the live mesh (clustering/decimation +
    // async BVH construction) — see applyMeshToPhysics() above.
    applyMeshToPhysics(mesh);

    // Visual occlusion: new static geometry, depth-only material.
    if (scene) {
        std::shared_ptr<VROGeometry> occlusionGeometry = buildOcclusionGeometry(mesh);
        if (occlusionGeometry) {
            std::shared_ptr<VRONode> node = std::make_shared<VRONode>();
            node->setGeometry(occlusionGeometry);
            scene->getRootNode()->addChildNode(node);
        } else {
            pwarn("VROARWorldMesh::attachResolvedMesh: failed to build occlusion geometry");
        }
    }
}

std::shared_ptr<VROGeometry> VROARWorldMesh::buildOcclusionGeometry(std::shared_ptr<VROARDepthMesh> mesh) {
    if (!mesh || !mesh->isValid()) {
        return nullptr;
    }

    const std::vector<VROVector3f>& vertices = mesh->getVertices();
    const std::vector<int>&         indices  = mesh->getIndices();
    if (vertices.empty() || indices.empty()) {
        return nullptr;
    }

    // Depth-only occlusion material: writes depth, no color output — the
    // mesh is never itself visible but still z-tests virtual content behind
    // it. Unlit (Constant) since color never reaches the screen anyway.
    std::shared_ptr<VROMaterial> material = std::make_shared<VROMaterial>();
    material->setColorWriteMask(VROColorMaskNone);
    material->setWritesToDepthBuffer(true);
    material->setReadsFromDepthBuffer(true);
    material->setCullMode(VROCullMode::None);
    material->setLightingModel(VROLightingModel::Constant);

    // Build interleaved position/uv/normal/tangent layout expected by
    // VROShapeUtilBuildGeometrySources (same helper VROBox uses). UVs/tangents
    // are unused by an occlusion-only material; normals are a placeholder
    // direction — real per-vertex normals would require averaging adjacent
    // face normals across the shared-index depth mesh, which buys nothing
    // here since color output (and therefore lighting) never reaches the screen.
    size_t numVertices = vertices.size();
    std::vector<VROShapeVertexLayout> layout(numVertices);
    for (size_t i = 0; i < numVertices; ++i) {
        layout[i].x = vertices[i].x;
        layout[i].y = vertices[i].y;
        layout[i].z = vertices[i].z;
        layout[i].u = 0.f;
        layout[i].v = 0.f;
        layout[i].nx = 0.f;
        layout[i].ny = 1.f;
        layout[i].nz = 0.f;
        layout[i].tx = 1.f;
        layout[i].ty = 0.f;
        layout[i].tz = 0.f;
        layout[i].tw = 1.f;
    }

    std::shared_ptr<VROData> vertexData = std::make_shared<VROData>(
        (void *)layout.data(), (int)(sizeof(VROShapeVertexLayout) * numVertices));
    std::vector<std::shared_ptr<VROGeometrySource>> sources =
        VROShapeUtilBuildGeometrySources(vertexData, numVertices);

    std::shared_ptr<VROData> indexData = std::make_shared<VROData>(
        (void *)indices.data(), (int)(sizeof(int) * indices.size()));
    std::shared_ptr<VROGeometryElement> element = std::make_shared<VROGeometryElement>(
        indexData, VROGeometryPrimitiveType::Triangle,
        (int)(indices.size() / 3), (int)sizeof(int));

    std::shared_ptr<VROGeometry> geometry = std::make_shared<VROGeometry>(
        sources, std::vector<std::shared_ptr<VROGeometryElement>>{element});
    geometry->setMaterials({material});
    return geometry;
}
