//
//  VROMeshSimplifier.cpp
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

#include "VROMeshSimplifier.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <vector>

namespace {
const int kMaxFan = 24;           // the most triangles round a vertex that is taken out, or that takes one in
const float kMinFacing = 0.5f;    // cosine between a new triangle and the surface around the vertex it replaces
const float kMinShape = 0.1f;     // 1 for an equilateral triangle, 0 for a sliver

struct Vec { float x, y, z; };
inline Vec operator+(const Vec &a, const Vec &b) { return Vec{a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec operator-(const Vec &a, const Vec &b) { return Vec{a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec operator*(const Vec &a, float s) { return Vec{a.x * s, a.y * s, a.z * s}; }
inline float dot(const Vec &a, const Vec &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(const Vec &a) { return std::sqrt(dot(a, a)); }
inline float turn(const Vec &a, const Vec &b) { return a.x * b.y - a.y * b.x; }
inline Vec cross(const Vec &a, const Vec &b) { return Vec{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, turn(a, b)}; }

float segmentDistance(const Vec &p, const Vec &a, const Vec &b) {
    const Vec ab = b - a, ap = p - a;
    const float l = dot(ab, ab), t = l > 0 ? std::min(1.0f, std::max(0.0f, dot(ap, ab) / l)) : 0;
    return length(ap - ab * t);
}

// To the triangle (0, a, b), whose normal is n.
float triangleDistance(const Vec &p, const Vec &a, const Vec &b, const Vec &n) {
    if (dot(cross(n, a), p) >= 0 && dot(cross(n, b - a), p - a) >= 0 && dot(cross(b, n), p) >= 0) {
        return std::fabs(dot(n, p)) / length(n);
    }
    const Vec o = {0, 0, 0};
    return std::min(segmentDistance(p, o, a), std::min(segmentDistance(p, a, b), segmentDistance(p, b, o)));
}

// Corner c is vertex _tri[c] of triangle c / 3. Half-edge c runs from it to corner next(c).
inline int next(int c) { return c % 3 == 2 ? c - 2 : c + 1; }
inline int prev(int c) { return c % 3 == 0 ? c + 2 : c - 1; }

class Simplifier {
public:
    Simplifier(const VROARDepthMesh &mesh, float maxError) : _mesh(mesh), _maxError(maxError), _mark(0) {
        const std::vector<int> &in = mesh.getIndices();
        const std::vector<VROVector3f> &points = mesh.getVertices();
        const int count = (int) points.size();
        _tri.reserve(in.size());
        for (size_t i = 0; i + 2 < in.size(); i += 3) {
            const int a = in[i], b = in[i + 1], c = in[i + 2];
            const bool inside = std::min(a, std::min(b, c)) >= 0 && std::max(a, std::max(b, c)) < count;
            if (inside && a != b && b != c && c != a) _tri.insert(_tri.end(), &in[i], &in[i] + 3);
        }
        for (int v = 0; v < count; v++) {
            _source.push_back(v);
            _at.push_back(Vec{points[v].x, points[v].y, points[v].z});
        }
        _locked.assign(count, 0);
        pairEdges();
        splitVertices();
    }

    void run() {
        const int count = (int) _at.size();
        _goneFromEdge.assign(count, -1);
        _goneFromFace.assign(_tri.size() / 3, -1);
        _nextGone.assign(count, -1);
        _due.assign(count, 0);
        _marked.assign(count, 0);
        int live = count;
        for (int pass = 0, removed = live; removed * 100LL > live; pass++) {
            removed = 0;
            for (int u = 0; u < count; u++) {
                const int j = _due[u] == pass ? target(u) : -1;
                if (j < 0) continue;
                collapse(u, j);
                // Neighbours wait for the next pass, which keeps the triangles even in size.
                for (int i = 0; i < _size; i++) _due[_ring[i]] = pass + 1;
                removed++;
            }
            live -= removed;
        }
    }

    std::shared_ptr<VROARDepthMesh> result() const {
        const std::vector<float> &confidences = _mesh.getConfidences();
        std::vector<int> number(_at.size(), -1), indices;
        std::vector<VROVector3f> vertices;
        std::vector<float> kept;
        for (size_t c = 0; c < _tri.size(); c++) {
            const int v = _tri[c];
            if (_tri[c - c % 3] < 0) continue;
            if (number[v] < 0) {
                const size_t source = _source[v];
                number[v] = (int) vertices.size();
                vertices.push_back(_mesh.getVertices()[source]);
                kept.push_back(source < confidences.size() ? confidences[source] : 1.0f);
            }
            indices.push_back(number[v]);
        }
        return std::make_shared<VROARDepthMesh>(std::move(vertices), std::move(indices), std::move(kept), _mesh.getSource());
    }

private:
    const VROARDepthMesh &_mesh;
    const float _maxError;
    std::vector<int> _tri;        // three corners per triangle; the first is -1 once it is gone
    std::vector<int> _across;     // per half-edge the one on the other side, -1 at a border
    std::vector<Vec> _at;
    std::vector<int> _source;     // the input vertex
    std::vector<int> _corner;     // one corner of each vertex; at a border the one its fan starts with
    std::vector<char> _locked;
    // Every vertex taken out is listed with the triangle, or the border edge (by its first vertex), that it lies on now.
    std::vector<int> _goneFromFace, _goneFromEdge, _nextGone;
    std::vector<int> _due, _marked;   // the pass in which to try each vertex; the last fan it was part of

    // The fan in hand. Its spokes go to the neighbours, counterclockwise and twice round, in a frame with z along its normal.
    int _mark, _faces, _size, _fan[kMaxFan], _ring[kMaxFan + 1];
    bool _open;
    Vec _spoke[2 * kMaxFan + 2], _axis[3];
    std::vector<int> _gone, _home;   // the vertices its triangles hold, and the new triangle for each

    Vec local(const Vec &p) const { return Vec{dot(p, _axis[0]), dot(p, _axis[1]), dot(p, _axis[2])}; }

    // Where more than two triangles share an edge, each joins the flattest partner left, so that sheets stay whole. A
    // triangle left over locks the edge, or the surface would open there.
    void pairEdges() {
        const int count = (int) _at.size();
        _across.assign(_tri.size(), -1);
        std::vector<int> start(count + 2, 0), corners(_tri.size());
        for (size_t c = 0; c < _tri.size(); c++) start[_tri[c] + 2]++;
        for (int v = 0; v < count; v++) start[v + 2] += start[v + 1];
        for (size_t c = 0; c < _tri.size(); c++) corners[start[_tri[c] + 1]++] = (int) c;
        for (int v = 0; v < count; v++) {
            const int *mine = corners.data() + start[v];
            const int n = start[v + 1] - start[v];
            for (int i = 0; i < n; i++) {
                const int a = mine[i], w = _tri[next(a)];
                int leaving = 0, arriving = 0, partner = -1;
                for (int j = 0; j < n; j++) {
                    leaving += _tri[next(mine[j])] == w;
                    const int c = prev(mine[j]);
                    if (_tri[c] != w) continue;
                    arriving++;
                    if (_across[c] < 0 && (partner < 0 || flatness(a, c) > flatness(a, partner))) partner = c;
                }
                if (leaving != arriving && leaving + arriving > 1) _locked[v] = _locked[w] = 1;
                if (w < v || partner < 0) continue;
                _across[a] = partner;
                _across[partner] = a;
            }
        }
    }

    float flatness(int a, int b) const {
        const Vec p = _at[_tri[a]], q = _at[_tri[b]];
        const Vec m = cross(_at[_tri[next(a)]] - p, _at[_tri[prev(a)]] - p);
        const Vec n = cross(_at[_tri[next(b)]] - q, _at[_tri[prev(b)]] - q);
        return dot(m, n) / std::max(length(m) * length(n), FLT_MIN);
    }

    // Gives every separate fan its own vertex, so that sheets which only touch are simplified apart.
    void splitVertices() {
        _corner.assign(_at.size(), -1);
        std::vector<char> seen(_tri.size(), 0);
        for (int c = 0; c < (int) _tri.size(); c++) {
            if (seen[c]) continue;
            int first = c, v = _tri[c];
            while (_across[first] >= 0 && (first = next(_across[first])) != c) {}
            if (_corner[v] >= 0) {
                _source.push_back(v);
                _at.push_back(_at[v]);
                _locked.push_back(_locked[v]);
                _corner.push_back(-1);
                v = (int) _at.size() - 1;
            }
            _corner[v] = first;
            for (int k = first; k >= 0 && !seen[k]; k = _across[prev(k)]) {
                seen[k] = 1;
                _tri[k] = v;
            }
        }
    }

    // Reads the fan of u. False when it is too large, folded over, or meets a neighbour twice.
    bool readFan(int u) {
        const int first = _corner[u];
        int c = first;
        _mark++;
        _faces = 0;
        _open = _across[first] < 0;
        do {
            if (_faces == kMaxFan) return false;
            _fan[_faces] = c;
            _ring[_faces++] = _tri[next(c)];
            c = _across[prev(c)];
        } while (c >= 0 && c != first);
        _size = _faces;
        if (_open) _ring[_size++] = _tri[prev(_fan[_faces - 1])];
        for (int i = 0; i < _size; i++) {
            if (_marked[_ring[i]] == _mark) return false;
            _marked[_ring[i]] = _mark;
            _spoke[i + _size] = _spoke[i] = _at[_ring[i]] - _at[u];
        }
        Vec up = {0, 0, 0};
        for (int i = 0; i < _faces; i++) up = up + cross(_spoke[i], _spoke[i + 1]);
        const float l = length(up);
        if (!(l > 0)) return false;
        const Vec side = std::fabs(up.x) > 0.6f * l ? Vec{-up.y, up.x, 0} : Vec{0, -up.z, up.y};
        _axis[2] = up * (1 / l);
        _axis[0] = side * (1 / length(side));
        _axis[1] = cross(_axis[2], _axis[0]);
        for (int i = 0; i < _size; i++) _spoke[i + _size] = _spoke[i] = local(_spoke[i]);
        for (int i = 0; i < _faces; i++) if (turn(_spoke[i], _spoke[i + 1]) <= 0) return false;
        return true;
    }

    // The neighbour to move u to, as an index into the ring, or -1.
    int target(int u) {
        if (_locked[u] || _corner[u] < 0 || !readFan(u) || _size < 3) return -1;
        _gone.clear();
        for (int i = 0; i < _faces; i++) {
            for (int p = _goneFromFace[_fan[i] / 3]; p >= 0; p = _nextGone[p]) _gone.push_back(p);
        }
        if (!_open) _gone.push_back(u);
        // The three neighbours nearest the fan's plane, so on a ridge those along it. At a border, the two along it.
        for (int tries = 0, tried = 0; tries < 3; tries++) {
            int j = -1;
            for (int k = 0; k < _size; k += _open ? _size - 1 : 1) {
                if (!(tried >> k & 1) && (j < 0 || std::fabs(_spoke[k].z) < std::fabs(_spoke[j].z))) j = k;
            }
            if (j < 0) return -1;
            if (fits(u, j) && closes(u, j)) return j;
            tried |= 1 << j;
        }
        return -1;
    }

    // Whether the surface stays within the error when u goes to ring vertex j. Fills _home.
    bool fits(int u, int j) {
        const Vec to = _spoke[j], centre = _at[u];
        const int from = j + 1, faces = _size - 2;
        Vec edge[kMaxFan + 1], n[kMaxFan];
        for (int i = 0; i <= faces; i++) edge[i] = _spoke[from + i] - to;
        for (int i = 0; i < faces; i++) {
            const Vec far = edge[i + 1] - edge[i];
            n[i] = cross(edge[i], edge[i + 1]);
            const float l = length(n[i]), size = dot(edge[i], edge[i]) + dot(edge[i + 1], edge[i + 1]) + dot(far, far);
            if (n[i].z <= kMinFacing * l || 3.4641f * l <= kMinShape * size) return false;
        }
        if (_open) {
            const Vec end = _spoke[_size - 1 - j];
            if (segmentDistance(Vec{0, 0, 0}, to, end) > _maxError) return false;
            for (int side = 0; side < 2; side++) {
                for (int p = _goneFromEdge[side ? _ring[_size - 1] : u]; p >= 0; p = _nextGone[p]) {
                    if (segmentDistance(local(_at[p] - centre), to, end) > _maxError) return false;
                }
            }
        }
        // The old and the new surface are furthest apart where an old spoke passes over a new one. Without this check
        // the surface can swing far out between vertices that all still fit.
        for (int i = _open && j ? 0 : 1; i < (_open && !j ? faces + 1 : faces); i++) {
            const float side = turn(to, edge[i]);
            for (int m = side > 0 ? j + 1 : from + i + 1; m < (side > 0 ? from + i : j + _size); m++) {
                const Vec &old = _spoke[m];
                const float d = turn(old, edge[i]), a = side / d, b = turn(to, old) / d;
                if (!(a > 0 && a < 1 && b > 0 && b < 1)) continue;
                if (std::fabs(a * old.z - to.z - b * edge[i].z) > _maxError) return false;
            }
        }
        _home.resize(_gone.size());
        for (size_t q = 0; q < _gone.size(); q++) {
            const Vec p = local(_at[_gone[q]] - centre) - to;
            float nearest = FLT_MAX;
            // The triangle below it in the first round, any other in the second.
            for (int i = 0; i < 2 * faces && nearest > _maxError; i++) {
                const Vec &a = edge[i % faces], &b = edge[i % faces + 1];
                if (i < faces && (turn(a, p) < 0 || turn(b, p) > 0)) continue;
                nearest = triangleDistance(p, a, b, n[i % faces]);
                _home[q] = i % faces;
            }
            if (nearest > _maxError) return false;
        }
        return true;
    }

    // Whether the edge from u to ring vertex j can close up without folding or pinching the surface.
    bool closes(int u, int j) const {
        const int first = _corner[_ring[j]];
        int shared = 0, around = 0, c = first;
        do {
            const int w = _tri[next(c)], last = _tri[prev(c)];
            shared += w != u && _marked[w] == _mark;
            c = _across[prev(c)];
            if (c < 0) shared += last != u && _marked[last] == _mark;
            around++;
        } while (c >= 0 && c != first && around < kMaxFan);
        if ((c >= 0 && c != first) || shared != (_open ? 1 : 2) || around + _faces - 4 > kMaxFan) return false;
        // Of the triangles that go, the two others next to each must not end up back to back.
        for (int side = 0; side < 2; side++) {
            if (_open && side == (j == 0)) continue;
            const int d = _fan[side ? (j + _size - 1) % _size : j];
            const int a = _across[next(d)], b = _across[side ? d : prev(d)];
            if (a >= 0 && b >= 0 && _tri[prev(a)] == _tri[prev(b)]) return false;
        }
        return true;
    }

    void collapse(int u, int j) {
        const int v = _ring[j];
        for (int i = 0; i < _faces; i++) {
            _goneFromFace[_fan[i] / 3] = -1;
            _tri[_fan[i]] = v;
        }
        for (size_t q = 0; q < _gone.size(); q++) {
            int &list = _goneFromFace[_fan[(j + 1 + _home[q]) % _size] / 3];
            _nextGone[_gone[q]] = list;
            list = _gone[q];
        }
        if (_open) {
            int &list = _goneFromEdge[_ring[_size - 1]];
            _nextGone[u] = _goneFromEdge[u];
            for (int p = u, after; p >= 0; p = after) {
                after = _nextGone[p];
                _nextGone[p] = list;
                list = p;
            }
        }
        // Takes out the triangle on each side of the edge from u to v, and joins what lies across its other two edges.
        const int ahead = _open && j ? _corner[u] : _fan[(j + 1) % _size];
        for (int side = 0; side < 2; side++) {
            if (_open && side == (j == 0)) continue;
            const int d = _fan[side ? (j + _size - 1) % _size : j], far = _tri[side ? next(d) : prev(d)];
            const int a = _across[side ? d : next(d)], b = _across[side ? next(d) : prev(d)];
            if (a >= 0) _across[a] = b;
            if (b >= 0) _across[b] = a;
            if (_corner[far] / 3 == d / 3) _corner[far] = a;
            if (_corner[v] / 3 == d / 3) _corner[v] = ahead;
            _tri[d - d % 3] = -1;
        }
        _corner[u] = -1;
    }
};

}

std::shared_ptr<VROARDepthMesh> simplifyMesh(const VROARDepthMesh &mesh, float maxError) {
    Simplifier simplifier(mesh, maxError);
    if (maxError > 0) simplifier.run();
    return simplifier.result();
}
