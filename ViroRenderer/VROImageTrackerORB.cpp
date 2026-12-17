//
//  VROImageTrackerORB.cpp
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.
//

#include "VROImageTrackerORB.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

const int kLevels = 4;
const float kLevelScale = 1.3f;
const int kFastThreshold = 20;
const int kBorder = 20;              // keeps the rotated descriptor pattern inside the image
const int kOrientationRadius = 15;
const int kPatternRadius = 13;
const int kMaxHamming = 64;
const float kRatio = 0.8f;
const int kRansacIterations = 1000;
const double kRansacThreshold = 4.0; // frame pixels

struct Plane {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    uint8_t at(int x, int y) const { return px[(size_t) y * w + x]; }
};

Plane fromImage(const VROGrayImage &img) {
    Plane p;
    p.w = img.width;
    p.h = img.height;
    p.px.resize((size_t) p.w * p.h);
    for (int y = 0; y < p.h; ++y) {
        memcpy(&p.px[(size_t) y * p.w], img.data + (size_t) y * img.stride, p.w);
    }
    return p;
}

Plane downscale(const Plane &src, float scale) {
    Plane d;
    d.w = std::max(1, (int) std::lround(src.w / scale));
    d.h = std::max(1, (int) std::lround(src.h / scale));
    d.px.resize((size_t) d.w * d.h);
    for (int y = 0; y < d.h; ++y) {
        float sy = std::min((y + 0.5f) * scale - 0.5f, (float) src.h - 1.001f);
        sy = std::max(sy, 0.f);
        int y0 = (int) sy;
        float fy = sy - y0;
        for (int x = 0; x < d.w; ++x) {
            float sx = std::min((x + 0.5f) * scale - 0.5f, (float) src.w - 1.001f);
            sx = std::max(sx, 0.f);
            int x0 = (int) sx;
            float fx = sx - x0;
            float v = src.at(x0, y0) * (1 - fx) * (1 - fy) + src.at(x0 + 1, y0) * fx * (1 - fy)
                    + src.at(x0, y0 + 1) * (1 - fx) * fy + src.at(x0 + 1, y0 + 1) * fx * fy;
            d.px[(size_t) y * d.w + x] = (uint8_t) std::lround(v);
        }
    }
    return d;
}

Plane boxBlur5(const Plane &src) {
    Plane tmp = src, out = src;
    for (int y = 0; y < src.h; ++y) {
        for (int x = 2; x < src.w - 2; ++x) {
            int s = 0;
            for (int k = -2; k <= 2; ++k) s += src.at(x + k, y);
            tmp.px[(size_t) y * src.w + x] = (uint8_t) (s / 5);
        }
    }
    for (int y = 2; y < src.h - 2; ++y) {
        for (int x = 0; x < src.w; ++x) {
            int s = 0;
            for (int k = -2; k <= 2; ++k) s += tmp.at(x, y + k);
            out.px[(size_t) y * src.w + x] = (uint8_t) (s / 5);
        }
    }
    return out;
}

const int kCircle[16][2] = {
    {0, -3}, {1, -3}, {2, -2}, {3, -1}, {3, 0}, {3, 1}, {2, 2}, {1, 3},
    {0, 3}, {-1, 3}, {-2, 2}, {-3, 1}, {-3, 0}, {-3, -1}, {-2, -2}, {-1, -3}};

/** FAST-9 score, or 0 when the pixel is not a corner. */
int fastScore(const Plane &p, int x, int y) {
    int c = p.at(x, y);
    int ring[16];
    for (int i = 0; i < 16; ++i) ring[i] = p.at(x + kCircle[i][0], y + kCircle[i][1]);
    for (int sign = -1; sign <= 1; sign += 2) {
        int run = 0;
        for (int i = 0; i < 16 + 9; ++i) {
            int d = (ring[i % 16] - c) * sign;
            run = d > kFastThreshold ? run + 1 : 0;
            if (run >= 9) {
                int score = 0;
                for (int k = 0; k < 16; ++k) score += std::max(0, (ring[k] - c) * sign - kFastThreshold);
                return score;
            }
        }
    }
    return 0;
}

struct PatternPair { int8_t x1, y1, x2, y2; };

/** 256 fixed point pairs inside the pattern radius, the same on every run. */
const std::vector<PatternPair> &pattern() {
    static std::vector<PatternPair> pairs = [] {
        std::vector<PatternPair> out;
        uint32_t s = 0x9E3779B9u;
        auto next = [&s]() {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            return s;
        };
        auto coord = [&]() {
            // Roughly Gaussian (sum of three uniforms), clamped to the radius.
            int v = 0;
            for (int i = 0; i < 3; ++i) v += (int) (next() % 19) - 9;
            return (int) std::max(-kPatternRadius, std::min(kPatternRadius, v));
        };
        while (out.size() < 256) {
            PatternPair p{(int8_t) coord(), (int8_t) coord(), (int8_t) coord(), (int8_t) coord()};
            if (p.x1 * p.x1 + p.y1 * p.y1 > kPatternRadius * kPatternRadius) continue;
            if (p.x2 * p.x2 + p.y2 * p.y2 > kPatternRadius * kPatternRadius) continue;
            if (p.x1 == p.x2 && p.y1 == p.y2) continue;
            out.push_back(p);
        }
        return out;
    }();
    return pairs;
}

float orientation(const Plane &p, int x, int y) {
    double m01 = 0, m10 = 0;
    for (int dy = -kOrientationRadius; dy <= kOrientationRadius; ++dy) {
        int span = (int) std::sqrt((double) (kOrientationRadius * kOrientationRadius - dy * dy));
        for (int dx = -span; dx <= span; ++dx) {
            int v = p.at(x + dx, y + dy);
            m10 += dx * v;
            m01 += dy * v;
        }
    }
    return (float) std::atan2(m01, m10);
}

int hamming(const std::array<uint32_t, 8> &a, const std::array<uint32_t, 8> &b) {
    int d = 0;
    for (int i = 0; i < 8; ++i) d += __builtin_popcount(a[i] ^ b[i]);
    return d;
}

// ── Linear algebra for the homography ───────────────────────────────────────

/** Solves A x = b (n x n, row-major) by Gaussian elimination with partial pivoting. */
bool solve(std::vector<double> A, std::vector<double> b, int n, std::vector<double> &x) {
    for (int col = 0; col < n; ++col) {
        int piv = col;
        for (int r = col + 1; r < n; ++r) {
            if (std::fabs(A[r * n + col]) > std::fabs(A[piv * n + col])) piv = r;
        }
        if (std::fabs(A[piv * n + col]) < 1e-12) return false;
        if (piv != col) {
            for (int k = 0; k < n; ++k) std::swap(A[col * n + k], A[piv * n + k]);
            std::swap(b[col], b[piv]);
        }
        for (int r = col + 1; r < n; ++r) {
            double f = A[r * n + col] / A[col * n + col];
            for (int k = col; k < n; ++k) A[r * n + k] -= f * A[col * n + k];
            b[r] -= f * b[col];
        }
    }
    x.assign(n, 0);
    for (int r = n - 1; r >= 0; --r) {
        double s = b[r];
        for (int k = r + 1; k < n; ++k) s -= A[r * n + k] * x[k];
        x[r] = s / A[r * n + r];
    }
    return true;
}

/** Least squares homography (h33 = 1) through the normal equations; exact for 4 points. */
bool fitHomography(const std::vector<std::array<double, 2>> &s, const std::vector<std::array<double, 2>> &d,
                   std::array<double, 9> &H) {
    std::vector<double> AtA(64, 0), Atb(8, 0);
    for (size_t i = 0; i < s.size(); ++i) {
        double x = s[i][0], y = s[i][1], u = d[i][0], v = d[i][1];
        double r1[8] = {x, y, 1, 0, 0, 0, -u * x, -u * y};
        double r2[8] = {0, 0, 0, x, y, 1, -v * x, -v * y};
        for (int a = 0; a < 8; ++a) {
            for (int b = 0; b < 8; ++b) AtA[a * 8 + b] += r1[a] * r1[b] + r2[a] * r2[b];
            Atb[a] += r1[a] * u + r2[a] * v;
        }
    }
    std::vector<double> h;
    if (!solve(AtA, Atb, 8, h)) return false;
    for (int i = 0; i < 8; ++i) H[i] = h[i];
    H[8] = 1;
    return true;
}

/** Hartley normalisation: centroid to the origin, mean distance sqrt(2). */
std::array<double, 9> normaliser(const std::vector<std::array<float, 2>> &p,
                                 std::vector<std::array<double, 2>> &out) {
    double cx = 0, cy = 0;
    for (auto &q : p) { cx += q[0]; cy += q[1]; }
    cx /= p.size(); cy /= p.size();
    double md = 0;
    for (auto &q : p) md += std::hypot(q[0] - cx, q[1] - cy);
    md /= p.size();
    double s = md > 0 ? std::sqrt(2.0) / md : 1;
    out.resize(p.size());
    for (size_t i = 0; i < p.size(); ++i) out[i] = {(p[i][0] - cx) * s, (p[i][1] - cy) * s};
    return {s, 0, -s * cx, 0, s, -s * cy, 0, 0, 1};
}

std::array<double, 9> mul3(const std::array<double, 9> &a, const std::array<double, 9> &b) {
    std::array<double, 9> r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) r[i * 3 + j] += a[i * 3 + k] * b[k * 3 + j];
    return r;
}

std::array<double, 9> inv3(const std::array<double, 9> &m) {
    double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6])
               + m[2] * (m[3] * m[7] - m[4] * m[6]);
    std::array<double, 9> r{};
    if (std::fabs(det) < 1e-15) return r;
    r[0] = (m[4] * m[8] - m[5] * m[7]) / det;
    r[1] = (m[2] * m[7] - m[1] * m[8]) / det;
    r[2] = (m[1] * m[5] - m[2] * m[4]) / det;
    r[3] = (m[5] * m[6] - m[3] * m[8]) / det;
    r[4] = (m[0] * m[8] - m[2] * m[6]) / det;
    r[5] = (m[2] * m[3] - m[0] * m[5]) / det;
    r[6] = (m[3] * m[7] - m[4] * m[6]) / det;
    r[7] = (m[1] * m[6] - m[0] * m[7]) / det;
    r[8] = (m[0] * m[4] - m[1] * m[3]) / det;
    return r;
}

bool project(const std::array<double, 9> &H, double x, double y, double &u, double &v) {
    double w = H[6] * x + H[7] * y + H[8];
    if (std::fabs(w) < 1e-12) return false;
    u = (H[0] * x + H[1] * y + H[2]) / w;
    v = (H[3] * x + H[4] * y + H[5]) / w;
    return true;
}

}  // namespace

// ── Detection ───────────────────────────────────────────────────────────────

std::vector<VROORBFeature> VROImageTrackerORB::detect(const VROGrayImage &image, int maxFeatures) {
    std::vector<VROORBFeature> all;
    if (!image.data || image.width < 2 * kBorder + 1 || image.height < 2 * kBorder + 1) return all;

    Plane level = fromImage(image);
    float scale = 1;
    double totalArea = 0;
    for (int l = 0; l < kLevels; ++l) totalArea += 1.0 / std::pow(kLevelScale * kLevelScale, l);

    for (int l = 0; l < kLevels; ++l) {
        if (l > 0) {
            level = downscale(level, kLevelScale);
            scale *= kLevelScale;
        }
        if (level.w < 2 * kBorder + 1 || level.h < 2 * kBorder + 1) break;
        int budget = (int) std::lround(maxFeatures / std::pow(kLevelScale * kLevelScale, l) / totalArea);

        std::vector<int> score((size_t) level.w * level.h, 0);
        for (int y = kBorder; y < level.h - kBorder; ++y)
            for (int x = kBorder; x < level.w - kBorder; ++x) score[(size_t) y * level.w + x] = fastScore(level, x, y);

        struct Cand { int x, y, s; };
        std::vector<Cand> cands;
        for (int y = kBorder; y < level.h - kBorder; ++y) {
            for (int x = kBorder; x < level.w - kBorder; ++x) {
                int s = score[(size_t) y * level.w + x];
                if (!s) continue;
                bool peak = true;
                for (int dy = -1; dy <= 1 && peak; ++dy)
                    for (int dx = -1; dx <= 1; ++dx)
                        if ((dx || dy) && score[(size_t) (y + dy) * level.w + x + dx] > s) { peak = false; break; }
                if (peak) cands.push_back({x, y, s});
            }
        }
        std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) { return a.s > b.s; });
        if ((int) cands.size() > budget) cands.resize(std::max(0, budget));

        Plane smooth = boxBlur5(level);
        const auto &pat = pattern();
        for (const Cand &c : cands) {
            VROORBFeature f;
            f.angle = orientation(level, c.x, c.y);
            f.x = (c.x + 0.5f) * scale - 0.5f;
            f.y = (c.y + 0.5f) * scale - 0.5f;
            f.level = l;
            float ca = std::cos(f.angle), sa = std::sin(f.angle);
            for (int i = 0; i < 256; ++i) {
                const PatternPair &p = pat[i];
                int ax = c.x + (int) std::lround(p.x1 * ca - p.y1 * sa);
                int ay = c.y + (int) std::lround(p.x1 * sa + p.y1 * ca);
                int bx = c.x + (int) std::lround(p.x2 * ca - p.y2 * sa);
                int by = c.y + (int) std::lround(p.x2 * sa + p.y2 * ca);
                if (smooth.at(ax, ay) < smooth.at(bx, by)) f.desc[i >> 5] |= 1u << (i & 31);
            }
            all.push_back(f);
        }
    }
    return all;
}

// ── Homography ──────────────────────────────────────────────────────────────

bool VROImageTrackerORB::findHomography(const std::vector<std::array<float, 2>> &src,
                                        const std::vector<std::array<float, 2>> &dst,
                                        std::array<double, 9> &H, std::vector<bool> &inlierMask) {
    const size_t n = src.size();
    if (n < 4 || dst.size() != n) return false;
    std::vector<std::array<double, 2>> ns, nd;
    std::array<double, 9> Ts = normaliser(src, ns);
    std::array<double, 9> Td = normaliser(dst, nd);
    std::array<double, 9> TdInv = inv3(Td);
    // The threshold in normalised destination units.
    double thr = kRansacThreshold * Td[0];
    double thr2 = thr * thr;

    uint32_t s = 0x12345678u;
    auto next = [&s]() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; };

    size_t best = 0;
    std::vector<bool> bestMask;
    for (int it = 0; it < kRansacIterations; ++it) {
        size_t idx[4];
        for (int k = 0; k < 4; ++k) {
            bool dup;
            do {
                idx[k] = next() % n;
                dup = false;
                for (int j = 0; j < k; ++j) dup |= idx[j] == idx[k];
            } while (dup);
        }
        std::vector<std::array<double, 2>> a(4), b(4);
        for (int k = 0; k < 4; ++k) { a[k] = ns[idx[k]]; b[k] = nd[idx[k]]; }
        std::array<double, 9> h;
        if (!fitHomography(a, b, h)) continue;
        std::vector<bool> mask(n, false);
        size_t count = 0;
        for (size_t i = 0; i < n; ++i) {
            double u, v;
            if (!project(h, ns[i][0], ns[i][1], u, v)) continue;
            double dx = u - nd[i][0], dy = v - nd[i][1];
            if (dx * dx + dy * dy < thr2) { mask[i] = true; ++count; }
        }
        if (count > best) {
            best = count;
            bestMask = mask;
            if (best > n * 0.9) break;
        }
    }
    if (best < kMinInliers) return false;

    // Refit on every inlier.
    std::vector<std::array<double, 2>> a, b;
    for (size_t i = 0; i < n; ++i) if (bestMask[i]) { a.push_back(ns[i]); b.push_back(nd[i]); }
    std::array<double, 9> h;
    if (!fitHomography(a, b, h)) return false;
    H = mul3(TdInv, mul3(h, Ts));
    for (double &x : H) x /= H[8];
    inlierMask = bestMask;
    return true;
}

// ── Tracker ─────────────────────────────────────────────────────────────────

VROImageTrackerORB::VROImageTrackerORB(const VROGrayImage &target, float physicalWidth, int maxFeatures)
    : _targetWidth(target.width), _targetHeight(target.height),
      _physicalWidth(physicalWidth), _maxFeatures(maxFeatures) {
    _targetFeatures = detect(target, maxFeatures);
}

VROImageTrackerResult VROImageTrackerORB::find(const VROGrayImage &frame, float fx, float fy, float cx, float cy) const {
    VROImageTrackerResult result;
    if (!isTrackable() || fx <= 0 || fy <= 0 || _physicalWidth <= 0) return result;
    std::vector<VROORBFeature> features = detect(frame, _maxFeatures);
    if (features.size() < kMinInliers) return result;

    std::vector<std::array<float, 2>> src, dst;
    for (const VROORBFeature &f : features) {
        int best = 257, second = 257;
        const VROORBFeature *match = nullptr;
        for (const VROORBFeature &t : _targetFeatures) {
            int d = hamming(f.desc, t.desc);
            if (d < best) { second = best; best = d; match = &t; }
            else if (d < second) second = d;
        }
        if (match && best <= kMaxHamming && best < kRatio * second) {
            src.push_back({match->x, match->y});
            dst.push_back({f.x, f.y});
        }
    }
    std::array<double, 9> H;
    std::vector<bool> mask;
    if (!findHomography(src, dst, H, mask)) return result;
    result.inliers = (int) std::count(mask.begin(), mask.end(), true);

    const double tw = _targetWidth, th = _targetHeight;
    const double corners[4][2] = {{0, 0}, {tw, 0}, {tw, th}, {0, th}};
    for (int i = 0; i < 4; ++i) {
        double u, v;
        if (!project(H, corners[i][0], corners[i][1], u, v)) return result;
        result.corners[i * 2] = (float) u;
        result.corners[i * 2 + 1] = (float) v;
    }

    // Target metres → target pixels, then the homography, then K⁻¹: [r1 r2 t] up to scale.
    double s = _physicalWidth / tw;
    std::array<double, 9> M = {1 / s, 0, tw / 2, 0, 1 / s, th / 2, 0, 0, 1};
    std::array<double, 9> Kinv = {1 / fx, 0, -cx / fx, 0, 1 / fy, -cy / fy, 0, 0, 1};
    std::array<double, 9> B = mul3(Kinv, mul3(H, M));
    double b1[3] = {B[0], B[3], B[6]}, b2[3] = {B[1], B[4], B[7]}, b3[3] = {B[2], B[5], B[8]};
    double n1 = std::sqrt(b1[0] * b1[0] + b1[1] * b1[1] + b1[2] * b1[2]);
    double n2 = std::sqrt(b2[0] * b2[0] + b2[1] * b2[1] + b2[2] * b2[2]);
    if (n1 < 1e-12 || n2 < 1e-12) return result;
    double lambda = 2 / (n1 + n2);
    if (b3[2] * lambda < 0) lambda = -lambda;   // the target is in front of the camera
    double r1[3], r2[3], r3[3], t[3];
    for (int i = 0; i < 3; ++i) { r1[i] = b1[i] * lambda; r2[i] = b2[i] * lambda; t[i] = b3[i] * lambda; }
    // Orthonormalise: the homography's columns are only approximately a rotation.
    double l1 = std::sqrt(r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2]);
    for (double &x : r1) x /= l1;
    double d = r1[0] * r2[0] + r1[1] * r2[1] + r1[2] * r2[2];
    for (int i = 0; i < 3; ++i) r2[i] -= d * r1[i];
    double l2 = std::sqrt(r2[0] * r2[0] + r2[1] * r2[1] + r2[2] * r2[2]);
    for (double &x : r2) x /= l2;
    r3[0] = r1[1] * r2[2] - r1[2] * r2[1];
    r3[1] = r1[2] * r2[0] - r1[0] * r2[2];
    r3[2] = r1[0] * r2[1] - r1[1] * r2[0];
    for (int i = 0; i < 3; ++i) {
        result.rotation[i * 3 + 0] = (float) r1[i];
        result.rotation[i * 3 + 1] = (float) r2[i];
        result.rotation[i * 3 + 2] = (float) r3[i];
        result.translation[i] = (float) t[i];
    }
    result.found = true;
    return result;
}
