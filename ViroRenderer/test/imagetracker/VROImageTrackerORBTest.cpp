// Drives the production VROImageTrackerORB on the host: a textured target is rendered into a
// camera frame from a known pose, and the tracker must find it and recover that pose.
//
//   c++ -std=c++17 -O2 -IViroRenderer ViroRenderer/VROImageTrackerORB.cpp \
//       ViroRenderer/test/imagetracker/VROImageTrackerORBTest.cpp -o /tmp/imagetracker && /tmp/imagetracker
#include <cmath>
#include <cstdio>
#include <vector>

#include "VROImageTrackerORB.h"

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static uint32_t rng = 1234567u;
static uint32_t nextRand() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/** A busy target: random rectangles and circles over noise. */
static std::vector<uint8_t> makeTarget(int w, int h) {
    std::vector<uint8_t> img((size_t) w * h);
    for (auto &p : img) p = (uint8_t) (100 + nextRand() % 40);
    for (int k = 0; k < 120; ++k) {
        int x0 = nextRand() % w, y0 = nextRand() % h, rw = 5 + nextRand() % 40, rh = 5 + nextRand() % 40;
        uint8_t v = (uint8_t) (nextRand() % 256);
        bool circle = nextRand() % 2;
        for (int y = y0; y < std::min(h, y0 + rh); ++y)
            for (int x = x0; x < std::min(w, x0 + rw); ++x) {
                if (circle) {
                    double dx = x - x0 - rw / 2.0, dy = y - y0 - rh / 2.0;
                    if (dx * dx / (rw * rw / 4.0) + dy * dy / (rh * rh / 4.0) > 1) continue;
                }
                img[(size_t) y * w + x] = v;
            }
    }
    return img;
}

struct Pose { double R[9]; double t[3]; };

static Pose makePose(double yawDeg, double pitchDeg, double rollDeg, double tx, double ty, double tz) {
    double a = yawDeg * M_PI / 180, b = pitchDeg * M_PI / 180, c = rollDeg * M_PI / 180;
    double Ry[9] = {cos(a), 0, sin(a), 0, 1, 0, -sin(a), 0, cos(a)};
    double Rx[9] = {1, 0, 0, 0, cos(b), -sin(b), 0, sin(b), cos(b)};
    double Rz[9] = {cos(c), -sin(c), 0, sin(c), cos(c), 0, 0, 0, 1};
    double T[9] = {0}, R[9] = {0};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) for (int k = 0; k < 3; ++k) T[i * 3 + j] += Ry[i * 3 + k] * Rx[k * 3 + j];
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) for (int k = 0; k < 3; ++k) R[i * 3 + j] += T[i * 3 + k] * Rz[k * 3 + j];
    Pose p;
    for (int i = 0; i < 9; ++i) p.R[i] = R[i];
    p.t[0] = tx; p.t[1] = ty; p.t[2] = tz;
    return p;
}

/** Renders the target (physical width W, centred) at pose into a fw x fh frame with intrinsics f, c. */
static std::vector<uint8_t> render(const std::vector<uint8_t> &target, int tw, int th, double W, const Pose &P,
                                   int fw, int fh, double f, double cx, double cy) {
    std::vector<uint8_t> frame((size_t) fw * fh);
    double s = W / tw;
    // Pixel ray through (x, y) hits the plane z_target = 0: solve for (u, v).
    for (int y = 0; y < fh; ++y) {
        for (int x = 0; x < fw; ++x) {
            uint8_t bg = (uint8_t) (60 + nextRand() % 20);
            double d[3] = {(x - cx) / f, (y - cy) / f, 1};
            // Plane: points R*(u,v,0)+t. Normal n = R col 2. Ray point = lambda*d.
            double n[3] = {P.R[2], P.R[5], P.R[8]};
            double denom = n[0] * d[0] + n[1] * d[1] + n[2] * d[2];
            double num = n[0] * P.t[0] + n[1] * P.t[1] + n[2] * P.t[2];
            frame[(size_t) y * fw + x] = bg;
            if (std::fabs(denom) < 1e-9) continue;
            double lambda = num / denom;
            if (lambda <= 0) continue;
            double q[3] = {lambda * d[0] - P.t[0], lambda * d[1] - P.t[1], lambda * d[2] - P.t[2]};
            double u = P.R[0] * q[0] + P.R[3] * q[1] + P.R[6] * q[2];   // Rᵀ q
            double v = P.R[1] * q[0] + P.R[4] * q[1] + P.R[7] * q[2];
            double px = u / s + tw / 2.0, py = v / s + th / 2.0;
            if (px < 0 || py < 0 || px >= tw - 1 || py >= th - 1) continue;
            int x0 = (int) px, y0 = (int) py;
            double fx = px - x0, fy = py - y0;
            double val = target[(size_t) y0 * tw + x0] * (1 - fx) * (1 - fy) + target[(size_t) y0 * tw + x0 + 1] * fx * (1 - fy)
                       + target[(size_t) (y0 + 1) * tw + x0] * (1 - fx) * fy + target[(size_t) (y0 + 1) * tw + x0 + 1] * fx * fy;
            int noisy = (int) std::lround(val) + (int) (nextRand() % 7) - 3;
            frame[(size_t) y * fw + x] = (uint8_t) std::max(0, std::min(255, noisy));
        }
    }
    return frame;
}

static double rotationErrorDeg(const float *R, const double *G) {
    // angle of Rᵀ G
    double tr = 0;
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) tr += R[k * 3 + i] * G[k * 3 + i];
    double c = std::max(-1.0, std::min(1.0, (tr - 1) / 2));
    return std::acos(c) * 180 / M_PI;
}

int main() {
    const int tw = 400, th = 300, fw = 640, fh = 480;
    const double W = 0.30, f = 500, cx = 320, cy = 240;
    std::vector<uint8_t> target = makeTarget(tw, th);
    VROGrayImage timg{target.data(), tw, th, tw};
    VROImageTrackerORB tracker(timg, (float) W);
    CHECK(tracker.isTrackable(), "target should be trackable");

    struct Case { const char *name; Pose pose; };
    Case cases[] = {
        {"facing", makePose(0, 0, 0, 0, 0, 0.5)},
        {"tilted", makePose(25, -15, 0, 0.04, -0.03, 0.55)},
        {"rolled", makePose(-10, 20, 30, -0.05, 0.02, 0.6)},
        {"far",    makePose(10, 5, -10, 0.02, 0.01, 0.9)},
    };
    for (const Case &c : cases) {
        std::vector<uint8_t> frame = render(target, tw, th, W, c.pose, fw, fh, f, cx, cy);
        VROGrayImage fimg{frame.data(), fw, fh, fw};
        VROImageTrackerResult r = tracker.find(fimg, (float) f, (float) f, (float) cx, (float) cy);
        CHECK(r.found, "%s: target not found", c.name);
        if (!r.found) continue;
        double dt = std::sqrt(std::pow(r.translation[0] - c.pose.t[0], 2) + std::pow(r.translation[1] - c.pose.t[1], 2)
                              + std::pow(r.translation[2] - c.pose.t[2], 2));
        double dr = rotationErrorDeg(r.rotation.data(), c.pose.R);
        std::printf("%-7s inliers %4d  translation error %.1f mm  rotation error %.2f deg\n", c.name, r.inliers, dt * 1000, dr);
        CHECK(dt < 0.02 * c.pose.t[2] / 0.5, "%s: translation off by %.3f m", c.name, dt);
        CHECK(dr < 3.0, "%s: rotation off by %.2f deg", c.name, dr);
    }

    // A frame without the target must not report it.
    std::vector<uint8_t> other = makeTarget(fw, fh);
    VROGrayImage oimg{other.data(), fw, fh, fw};
    VROImageTrackerResult none = tracker.find(oimg, (float) f, (float) f, (float) cx, (float) cy);
    CHECK(!none.found, "found the target in an unrelated frame (%d inliers)", none.inliers);

    // A blank target has nothing to track.
    std::vector<uint8_t> blank((size_t) tw * th, 128);
    VROGrayImage bimg{blank.data(), tw, th, tw};
    CHECK(!VROImageTrackerORB(bimg, (float) W).isTrackable(), "a blank target should not be trackable");

    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
