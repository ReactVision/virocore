//
//  VROTSDFVolume.cpp
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

#include "VROTSDFVolume.h"
#include "VROARFrame.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace {

    /* Floor division, so a negative coordinate lands in the block below rather than rounding
       toward zero and folding the two sides of the origin onto each other. */
    inline int floorDiv(int a, int b) {
        int q = a / b;
        if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
        return q;
    }

    inline int floorMod(int a, int b) {
        int r = a % b;
        if (r != 0 && ((r < 0) != (b < 0))) r += b;
        return r;
    }

    inline int floorToInt(float v) {
        return (int)std::floor(v);
    }

    // Caps a voxel's weight so a surface that moves can still be corrected rather than being
    // pinned by thousands of old observations.
    const float kMaxWeight = 64.0f;

    // Zero would make a sample invisible, and no confidence does not mean the depth is worthless.
    const float kMinConfidenceWeight = 0.05f;

    // Seeing through a voxel counts for less than seeing a surface in it: depth reads through
    // glass, gloss and thin things, and at full weight those would be erased.
    const float kFreeSpaceWeight = 0.2f;

    // A voxel weighing less is not surface yet: confident depth counts at once, doubtful depth when
    // a second image agrees. One image could otherwise leave a sheet where there is nothing, which
    // stays until the camera looks through it. Asking for a third image makes a room slow to appear.
    const float kMinSurfaceWeight = 2.0f * kMinConfidenceWeight;

}  // namespace

VROTSDFVolume::VROTSDFVolume(float voxelSize, float truncation, size_t maxBlocks)
    : _voxelSize(voxelSize > 0.0f ? voxelSize : 0.04f),
      _truncation(truncation > 0.0f ? truncation : 0.12f),
      _maxBlocks(maxBlocks > 0 ? maxBlocks : 16384) {
}

size_t VROTSDFVolume::getBytesPerBlock() {
    // The key, the value, the node's own pointer, and a share of the bucket array: libc++ and
    // libstdc++ both allocate a singly-linked node per element and keep load factor near one. An
    // estimate, but an estimate on the right side of the budget, which multiplying out the voxel
    // array alone was not.
    const size_t hashNodeOverhead = sizeof(uint64_t) + sizeof(void *) * 2;
    return sizeof(Block) + hashNodeOverhead;
}

uint64_t VROTSDFVolume::blockKey(int bx, int by, int bz) {
    const uint64_t mask = (1ull << 21) - 1;
    return ((uint64_t)(bx + (1 << 20)) & mask) << 42
         | ((uint64_t)(by + (1 << 20)) & mask) << 21
         | ((uint64_t)(bz + (1 << 20)) & mask);
}

void VROTSDFVolume::unpackKey(uint64_t key, int *bx, int *by, int *bz) {
    const uint64_t mask = (1ull << 21) - 1;
    *bz = (int)((key        ) & mask) - (1 << 20);
    *by = (int)((key >> 21  ) & mask) - (1 << 20);
    *bx = (int)((key >> 42  ) & mask) - (1 << 20);
}

void VROTSDFVolume::Surface::set(const CellVertex &vertex) {
    int16_t &slot = slots[vertex.cell];
    if (slot < 0) {
        slot = (int16_t) vertices.size();
        vertices.push_back(vertex);
    } else {
        vertices[slot] = vertex;
    }
}

void VROTSDFVolume::Surface::remove(int cell) {
    const int16_t slot = slots[cell];
    if (slot < 0) return;
    vertices[slot] = vertices.back();
    slots[vertices[slot].cell] = slot;
    slots[cell] = -1;
    vertices.pop_back();
}

VROTSDFVolume::Block *VROTSDFVolume::touchBlock(uint64_t key) {
    std::unique_ptr<Block> &block = _blocks[key];
    if (!block) block.reset(new Block());
    block->lastTouched = _frameCounter;
    _dirtyBlocks.insert(key);
    return block.get();
}

void VROTSDFVolume::integrate(const std::vector<VROVector3f> &points,
                              const std::vector<float> &confidences,
                              const VROVector3f &cameraPosition) {
    if (points.empty()) return;
    ++_frameCounter;

    // How far around a sample to touch: the truncation, in voxels.
    const int reach = std::max(1, (int)std::ceil(_truncation / _voxelSize));

    // Consecutive voxels mostly share a block, so the last one is kept rather than looked up again.
    uint64_t blockInHandKey = 0;
    Block *blockInHand = nullptr;

    for (size_t i = 0; i < points.size(); ++i) {
        const VROVector3f &p = points[i];
        const float w = (i < confidences.size()) ? std::max(0.0f, confidences[i]) : 1.0f;
        if (w <= 0.0f) continue;

        // Direction from the camera to the sample. Distances along it are what carries the sign:
        // the surface is at `dist`, so a voxel nearer the camera is in front of it and a voxel
        // past it is behind.
        VROVector3f ray = p.subtract(cameraPosition);
        const float dist = ray.magnitude();
        if (dist <= 1e-4f) continue;
        ray = ray.scale(1.0f / dist);

        const int cx = floorToInt(p.x / _voxelSize);
        const int cy = floorToInt(p.y / _voxelSize);
        const int cz = floorToInt(p.z / _voxelSize);

        for (int dz = -reach; dz <= reach; ++dz) {
            for (int dy = -reach; dy <= reach; ++dy) {
                for (int dx = -reach; dx <= reach; ++dx) {
                    const int gx = cx + dx, gy = cy + dy, gz = cz + dz;

                    // Voxel centre, in world space.
                    VROVector3f centre(((float)gx + 0.5f) * _voxelSize,
                                       ((float)gy + 0.5f) * _voxelSize,
                                       ((float)gz + 0.5f) * _voxelSize);

                    // Distance from the camera to the voxel, measured along the sample's ray.
                    const float t = centre.subtract(cameraPosition).dot(ray);
                    const float sdf = dist - t;

                    // Behind the surface by more than the truncation: that space is occluded, and
                    // nothing was observed about it.
                    if (sdf < -_truncation) continue;
                    // In front by more than the truncation: free space, which this volume does not
                    // model, so leave it alone rather than carving.
                    if (sdf > _truncation) continue;

                    // Off the ray: the sample says nothing about voxels to the side of it.
                    const VROVector3f onRay = cameraPosition.add(ray.scale(t));
                    if (centre.subtract(onRay).magnitude() > _voxelSize) continue;

                    const uint64_t key = blockKey(floorDiv(gx, kBlockSize),
                                                  floorDiv(gy, kBlockSize),
                                                  floorDiv(gz, kBlockSize));
                    if (!blockInHand || key != blockInHandKey) {
                        blockInHand = touchBlock(key);
                        blockInHandKey = key;
                    }
                    Voxel *v = &blockInHand->voxels[voxelIndex(floorMod(gx, kBlockSize),
                                                               floorMod(gy, kBlockSize),
                                                               floorMod(gz, kBlockSize))];

                    const float newWeight = v->weight + w;
                    v->sdf = (v->sdf * v->weight + sdf * w) / newWeight;
                    v->weight = std::min(newWeight, kMaxWeight);
                    _dirty = true;
                }
            }
        }
    }

    evictIfNeeded();
}

struct VROTSDFVolume::DepthView {
    const VROARDepthMap &map;
    const float maxDepth;
    const float *m;   // camera to world, column-major; the camera looks along -Z

    // World offsets from the camera, in camera axes with z pointing forward.
    VROVector3f toCamera(float x, float y, float z) const {
        x -= m[12]; y -= m[13]; z -= m[14];
        return { m[0] * x + m[1] * y + m[2] * z,
                 m[4] * x + m[5] * y + m[6] * z,
                 -(m[8] * x + m[9] * y + m[10] * z) };
    }
    float depthAt(int px, int py) const {
        const float depth = map.depth[(size_t)py * map.width + px];
        return depth > 0.0f && depth <= maxDepth ? depth : 0.0f;   // NaN fails both
    }
    float weightAt(int px, int py) const {
        if (map.confidence.empty()) return 1.0f;
        const int cx = px * map.confidenceWidth / map.width;
        const int cy = py * map.confidenceHeight / map.height;
        return std::max(kMinConfidenceWeight, map.confidence[(size_t)cy * map.confidenceWidth + cx]);
    }
    // Whether a sphere can project into the image. Errs towards yes.
    bool mayContain(const VROVector3f &centre, float radius) const {
        if (centre.z < -radius || centre.z > maxDepth + radius) return false;
        if (centre.z <= radius) return true;
        const float nearest = centre.z - radius;
        const float reachX = radius * (map.fx + std::fabs(centre.x) * map.fx / centre.z) / nearest;
        const float reachY = radius * (map.fy + std::fabs(centre.y) * map.fy / centre.z) / nearest;
        const float px = map.fx * centre.x / centre.z + map.cx;
        const float py = -map.fy * centre.y / centre.z + map.cy;
        return px >= -reachX && px <= map.width + reachX && py >= -reachY && py <= map.height + reachY;
    }
};

bool VROTSDFVolume::integrateBlock(const DepthView &view, int bx, int by, int bz, Block *block) {
    const VROARDepthMap &map = view.map;
    const float *m = view.m;
    bool changed = false;

    for (int lz = 0; lz < kBlockSize; ++lz) {
        for (int ly = 0; ly < kBlockSize; ++ly) {
            VROVector3f p = view.toCamera(((float)(bx * kBlockSize) + 0.5f) * _voxelSize,
                                          ((float)(by * kBlockSize + ly) + 0.5f) * _voxelSize,
                                          ((float)(bz * kBlockSize + lz) + 0.5f) * _voxelSize);
            for (int lx = 0; lx < kBlockSize; ++lx, p.x += m[0] * _voxelSize,
                                                    p.y += m[4] * _voxelSize,
                                                    p.z -= m[8] * _voxelSize) {
                if (p.z < 0.05f) continue;
                const float fpx = map.fx * p.x / p.z + map.cx + 0.5f;
                const float fpy = -map.fy * p.y / p.z + map.cy + 0.5f;
                if (!(fpx >= 0.0f && fpx < map.width && fpy >= 0.0f && fpy < map.height)) continue;
                const int px = (int)fpx, py = (int)fpy;

                const float depth = map.depth[(size_t)py * map.width + px];
                if (!(depth > 0.0f) || depth - p.z < -_truncation) continue;   // NaN too
                // Along the ray, not the optical axis, as the sampled path measures it.
                float sdf = (depth - p.z) * p.magnitude() / p.z;
                if (sdf < -_truncation) continue;
                // Nothing is fused past maxDepth, but seeing that far still clears what is nearer: well
                // nearer, as depth gets less exact with range and a hole here may not be filled again.
                if (depth > view.maxDepth
                    && (sdf <= _truncation || p.z > std::min(view.maxDepth, 0.7f * depth))) continue;

                Voxel &voxel = block->voxels[voxelIndex(lx, ly, lz)];
                float w = view.weightAt(px, py);
                if (sdf > _truncation) {
                    if (voxel.weight <= 0.0f || voxel.sdf >= _truncation) continue;   // already empty
                    sdf = _truncation;
                    w *= kFreeSpaceWeight;
                }
                const float newWeight = voxel.weight + w;
                voxel.sdf = (voxel.sdf * voxel.weight + sdf * w) / newWeight;
                voxel.weight = std::min(newWeight, kMaxWeight);
                changed = true;
            }
        }
    }
    return changed;
}

void VROTSDFVolume::integrate(const VROARDepthMap &map, float maxDepth) {
    if (map.width <= 0 || map.height <= 0 || map.fx <= 0.0f || map.fy <= 0.0f
        || map.depth.size() < (size_t)map.width * map.height
        || (!map.confidence.empty()
            && (map.confidenceWidth <= 0 || map.confidenceHeight <= 0
                || map.confidence.size() < (size_t)map.confidenceWidth * map.confidenceHeight))) return;
    ++_frameCounter;

    const float *m = map.cameraToWorld.getArray();
    const DepthView view = { map, maxDepth, m };
    const float blockEdge = _voxelSize * kBlockSize;

    // The blocks the surface passes through. At maxDepth neighbouring rays are half a block apart.
    std::unordered_set<uint64_t> surface;
    const int step = std::max(1, (int)(0.5f * blockEdge * std::min(map.fx, map.fy) / std::max(maxDepth, 0.1f)));
    uint64_t lastKey = 0;
    for (int py = 0; py < map.height; py += step) {
        for (int px = 0; px < map.width; px += step) {
            const float depth = view.depthAt(px, py);
            if (depth <= 0.0f) continue;
            const float rx = (px - map.cx) / map.fx, ry = -(py - map.cy) / map.fy;
            const VROVector3f ray(m[0] * rx + m[4] * ry - m[8],
                                  m[1] * rx + m[5] * ry - m[9],
                                  m[2] * rx + m[6] * ry - m[10]);
            for (int i = -2; i <= 2; ++i) {
                const float t = depth + _truncation * 0.5f * i;
                const uint64_t key = blockKey(floorToInt((m[12] + ray.x * t) / blockEdge),
                                              floorToInt((m[13] + ray.y * t) / blockEdge),
                                              floorToInt((m[14] + ray.z * t) / blockEdge));
                if (key != lastKey || surface.empty()) surface.insert(key);
                lastKey = key;
            }
        }
    }

    const float radius = blockEdge * 0.87f;   // half the diagonal
    int bx, by, bz;
    for (auto &entry : _blocks) {
        unpackKey(entry.first, &bx, &by, &bz);
        const VROVector3f centre = view.toCamera((bx + 0.5f) * blockEdge, (by + 0.5f) * blockEdge,
                                                 (bz + 0.5f) * blockEdge);
        if (!view.mayContain(centre, radius) || surface.count(entry.first)) continue;
        if (integrateBlock(view, bx, by, bz, entry.second.get())) {
            _dirtyBlocks.insert(entry.first);
            _dirty = true;
        }
    }
    for (uint64_t key : surface) {
        unpackKey(key, &bx, &by, &bz);
        if (integrateBlock(view, bx, by, bz, touchBlock(key))) _dirty = true;
    }

    evictIfNeeded();
}

void VROTSDFVolume::evictIfNeeded() {
    if (_blocks.size() <= _maxBlocks) return;

    // Oldest first, by the frame they were last written in.
    std::vector<std::pair<uint64_t, uint64_t>> byAge;  // (lastTouched, key)
    byAge.reserve(_blocks.size());
    for (const auto &entry : _blocks) {
        byAge.emplace_back(entry.second->lastTouched, entry.first);
    }
    const size_t excess = _blocks.size() - _maxBlocks;
    std::partial_sort(byAge.begin(), byAge.begin() + excess, byAge.end());
    for (size_t i = 0; i < excess; ++i) {
        _blocks.erase(byAge[i].second);
        // Its neighbours' cells no longer have those voxels behind them, so they have to be
        // reconsidered rather than left in the cache describing a surface that was dropped.
        _dirtyBlocks.insert(byAge[i].second);
    }
}

void VROTSDFVolume::reset() {
    _blocks.clear();
    _dirtyBlocks.clear();
    _frameCounter = 0;
    _dirty = true;
}

namespace {
    // The eight voxels of a cell, as offsets from its minimum corner.
    const int kCorner[8][3] = {
        {0,0,0}, {1,0,0}, {0,1,0}, {1,1,0},
        {0,0,1}, {1,0,1}, {0,1,1}, {1,1,1}
    };
    // The twelve edges, as pairs of corner indices.
    const int kEdge[12][2] = {
        {0,1},{2,3},{4,5},{6,7},   // along x
        {0,2},{1,3},{4,6},{5,7},   // along y
        {0,4},{1,5},{2,6},{3,7}    // along z
    };
}  // namespace

void VROTSDFVolume::remeshBlock(int bx, int by, int bz) {
    // A cell reads the voxels at its corner and one past it on each axis, so a voxel in this block
    // can be read by a cell that starts in the block before it. Recomputing from one short of the
    // origin covers that overlap; without it a changed block leaves a seam along its low faces.
    const int x0 = bx * kBlockSize - 1, y0 = by * kBlockSize - 1, z0 = bz * kBlockSize - 1;
    const int last = kBlockSize - 1;

    // Copy every voxel those cells read, one past the block on each side, so that a cell looks up
    // no blocks.
    constexpr int kSide = kBlockSize + 2;
    enum : uint8_t { kUnseen = 0, kInside = 1, kOutside = 2 };
    Block *blocks[3][3][3];
    float sdfs[kSide * kSide * kSide];
    float weights[kSide * kSide * kSide];
    uint8_t states[kSide * kSide * kSide];
    for (int z = 0; z < 3; ++z) {
    for (int y = 0; y < 3; ++y) {
    for (int x = 0; x < 3; ++x) {
        auto it = _blocks.find(blockKey(bx + x - 1, by + y - 1, bz + z - 1));
        blocks[z][y][x] = (it == _blocks.end()) ? nullptr : it->second.get();
    }}}
    auto blockOf = [](int i) { return (i + last) / kBlockSize; };   // of 0 to kSide - 1, as an index into blocks
    for (int z = 0, i = 0; z < kSide; ++z) {
    for (int y = 0; y < kSide; ++y) {
    for (int x = 0; x < kSide; ++x, ++i) {
        const Block *block = blocks[blockOf(z)][blockOf(y)][blockOf(x)];
        const Voxel voxel = block ? block->voxels[voxelIndex((x + last) & last, (y + last) & last, (z + last) & last)]
                                  : Voxel();
        sdfs[i] = voxel.sdf;
        weights[i] = voxel.weight;
        states[i] = voxel.weight < kMinSurfaceWeight ? kUnseen : voxel.sdf < 0.0f ? kInside : kOutside;
    }}}

    for (int z = 0; z <= kBlockSize; ++z) {
    for (int y = 0; y <= kBlockSize; ++y) {
    for (int x = 0; x <= kBlockSize; ++x) {
        ++_lastRemeshedCells;
        Block *owner = blocks[blockOf(z)][blockOf(y)][blockOf(x)];
        if (!owner) continue;
        const int cell = voxelIndex((x + last) & last, (y + last) & last, (z + last) & last);

        int corners[8];
        bool complete = true;
        uint8_t sides = 0;
        for (int c = 0; c < 8; ++c) {
            corners[c] = ((z + kCorner[c][2]) * kSide + y + kCorner[c][1]) * kSide + x + kCorner[c][0];
            complete = complete && states[corners[c]] != kUnseen;
            sides |= states[corners[c]];
        }
        if (!complete || sides != (kInside | kOutside)) {
            if (owner->surface) owner->surface->remove(cell);
            continue;
        }

        float sdf[8], wgt[8];
        for (int c = 0; c < 8; ++c) {
            sdf[c] = sdfs[corners[c]];
            wgt[c] = weights[corners[c]];
        }
        const int gx = x0 + x, gy = y0 + y, gz = z0 + z;

        // Average of the zero crossings on the edges that change sign. That average is what pulls
        // the vertex onto the surface instead of leaving it at the cell centre.
        VROVector3f sum;
        int crossings = 0;
        float confidence = 0.0f;
        for (int e = 0; e < 12; ++e) {
            const int a = kEdge[e][0], b = kEdge[e][1];
            if ((sdf[a] < 0.0f) == (sdf[b] < 0.0f)) continue;
            const float denom = sdf[a] - sdf[b];
            const float t = (std::fabs(denom) < 1e-9f) ? 0.5f : (sdf[a] / denom);
            // +0.5: an sdf belongs to the voxel's centre, and a centre sits half a voxel past its
            // index. Leaving it out puts the whole surface half a voxel off.
            VROVector3f pa((float)(gx + kCorner[a][0]) + 0.5f,
                           (float)(gy + kCorner[a][1]) + 0.5f,
                           (float)(gz + kCorner[a][2]) + 0.5f);
            VROVector3f pb((float)(gx + kCorner[b][0]) + 0.5f,
                           (float)(gy + kCorner[b][1]) + 0.5f,
                           (float)(gz + kCorner[b][2]) + 0.5f);
            sum = sum.add(pa.add(pb.subtract(pa).scale(t)));
            confidence += 0.5f * (wgt[a] + wgt[b]);
            ++crossings;
        }

        CellVertex cv;
        cv.cell = (int16_t) cell;
        cv.position = sum.scale(1.0f / (float)crossings).scale(_voxelSize);
        // Normalised back out of the weight cap, so it reads like the per-sample confidences the
        // non-fused path produces.
        cv.confidence = std::min(1.0f, confidence / (float)crossings / 8.0f);
        cv.cornerInside = sdf[0] < 0.0f;
        for (int axis = 0; axis < 3; ++axis) {
            cv.crossesAxis[axis] = (sdf[0] < 0.0f) != (sdf[1 << axis] < 0.0f);
        }
        if (!owner->surface) owner->surface.reset(new Surface());
        owner->surface->set(cv);
    }}}
}

void VROTSDFVolume::extractSurface(std::vector<VROVector3f> *outVertices,
                                   std::vector<float> *outConfidences,
                                   std::vector<int> *outIndices) const {
    if (outVertices) outVertices->clear();
    if (outConfidences) outConfidences->clear();
    if (outIndices) outIndices->clear();
    if (!outVertices || !outIndices) return;

    VROTSDFVolume *self = const_cast<VROTSDFVolume *>(this);
    self->_lastRemeshedCells = 0;

    // Only the blocks that moved since the last extraction, not the whole room.
    for (uint64_t key : _dirtyBlocks) {
        int bx, by, bz;
        unpackKey(key, &bx, &by, &bz);
        self->remeshBlock(bx, by, bz);
    }
    self->_dirtyBlocks.clear();

    // Number every cached vertex, then join them across the edges that change sign.
    size_t count = 0;
    for (const auto &entry : _blocks) {
        if (!entry.second->surface) continue;
        entry.second->surface->firstVertex = (int) count;
        count += entry.second->surface->vertices.size();
    }
    outVertices->reserve(count);
    if (outConfidences) outConfidences->reserve(count);
    outIndices->reserve(count * 6);
    for (const auto &entry : _blocks) {
        if (!entry.second->surface) continue;
        for (const CellVertex &vertex : entry.second->surface->vertices) {
            outVertices->push_back(vertex.position);
            if (outConfidences) outConfidences->push_back(vertex.confidence);
        }
    }

    for (const auto &entry : _blocks) {
        const Surface *surface = entry.second->surface.get();
        if (!surface || surface->vertices.empty()) continue;

        // A quad reaches back one cell along two axes: into this block (1) or the one before it (0).
        int bx, by, bz;
        unpackKey(entry.first, &bx, &by, &bz);
        const Surface *surfaces[2][2][2];
        for (int i = 0; i < 8; ++i) {
            const int x = i & 1, y = (i >> 1) & 1, z = i >> 2;
            auto it = (i == 7) ? _blocks.end() : _blocks.find(blockKey(bx + x - 1, by + y - 1, bz + z - 1));
            surfaces[z][y][x] = (i == 7) ? surface : (it == _blocks.end()) ? nullptr : it->second->surface.get();
        }
        auto vertexOf = [&](int x, int y, int z) -> int {
            const Surface *owner = surfaces[z >= 0][y >= 0][x >= 0];
            const int last = kBlockSize - 1;   // -1 wraps to it, in the block before
            const int slot = owner ? owner->slots[voxelIndex(x & last, y & last, z & last)] : -1;
            return slot < 0 ? -1 : owner->firstVertex + slot;
        };

        for (const CellVertex &vertex : surface->vertices) {
            const int x = vertex.cell % kBlockSize;
            const int y = vertex.cell / kBlockSize % kBlockSize;
            const int z = vertex.cell / (kBlockSize * kBlockSize);

            for (int axis = 0; axis < 3; ++axis) {
                if (!vertex.crossesAxis[axis]) continue;

                // The four cells sharing this edge are the ones offset back along the other two axes.
                const int a = (axis + 1) % 3, b = (axis + 2) % 3;
                int off[4][3] = {{0,0,0},{0,0,0},{0,0,0},{0,0,0}};
                off[1][a] = -1;
                off[2][a] = -1; off[2][b] = -1;
                off[3][b] = -1;

                int q[4];
                bool complete = true;
                for (int i = 0; i < 4; ++i) {
                    q[i] = vertexOf(x + off[i][0], y + off[i][1], z + off[i][2]);
                    if (q[i] < 0) { complete = false; break; }
                }
                if (!complete) continue;

                // Wind so the normal points away from the surface's inside, which is the side where
                // the sdf is negative.
                if (vertex.cornerInside) {
                    outIndices->push_back(q[0]); outIndices->push_back(q[1]); outIndices->push_back(q[2]);
                    outIndices->push_back(q[0]); outIndices->push_back(q[2]); outIndices->push_back(q[3]);
                } else {
                    outIndices->push_back(q[0]); outIndices->push_back(q[2]); outIndices->push_back(q[1]);
                    outIndices->push_back(q[0]); outIndices->push_back(q[3]); outIndices->push_back(q[2]);
                }
            }
        }
    }
}
