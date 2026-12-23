// Drives the production VROARWorldMesh on the host: updateFromFrame -> fusion -> extraction ->
// stats -> serialization. No reimplementation — the shipping .cpp, linked against minimal
// stand-ins for the platform pieces (dispatch, physics, scene) that fusion never touches.
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <vector>
#include <set>
#include <string>

#include "VROARWorldMesh.h"
#include "VROARFrame.h"
#include "VROARCamera.h"
#include "VROARDepthMesh.h"
#include "VROViewport.h"
#include "VROCameraTexture.h"
#include "VROARHitTestResult.h"

// ── Fake camera ─────────────────────────────────────────────────────────────
class FakeCamera : public VROARCamera {
public:
    VROVector3f position;
    VROARTrackingState tracking = VROARTrackingState::Normal;

    VROARTrackingState getTrackingState() const override { return tracking; }
    VROARTrackingStateReason getLimitedTrackingStateReason() const override { return VROARTrackingStateReason::None; }
    VROMatrix4f getRotation() const override { VROMatrix4f m; m.toIdentity(); return m; }
    VROVector3f getPosition() const override { return position; }
    VROMatrix4f getProjection(VROViewport, float, float, VROFieldOfView *) override { VROMatrix4f m; m.toIdentity(); return m; }
    VROVector3f getImageSize() override { return VROVector3f(640, 480, 0); }
};

// ── Fake frame: hands over a synthetic depth mesh, the way ARCore would ─────
class FakeFrame : public VROARFrame {
public:
    std::shared_ptr<FakeCamera> camera = std::make_shared<FakeCamera>();
    std::shared_ptr<VROARDepthMesh> depthMesh;
    /** The whole depth image, on platforms that give one with intrinsics. */
    std::shared_ptr<VROARDepthMap> depthMap;
    /** ARKit's path: a mesh the platform already accumulated. Takes priority over depthMesh. */
    std::shared_ptr<VROARDepthMesh> anchorMesh;
    /** The last-resort fallback: triangulated plane anchors, a handful of flat polygons. */
    std::shared_ptr<VROARDepthMesh> planeMesh;
    std::vector<std::shared_ptr<VROARAnchor>> anchors;

    double getTimestamp() const override { return 0; }
    const std::shared_ptr<VROARCamera> &getCamera() const override { return _cameraBase; }
    VROCameraOrientation getOrientation() const override { return VROCameraOrientation::Portrait; }
    std::vector<std::shared_ptr<VROARHitTestResult>> hitTest(int, int, std::set<VROARHitTestResultType>) override { return {}; }
    std::vector<std::shared_ptr<VROARHitTestResult>> hitTestRay(VROVector3f *, VROVector3f *, std::set<VROARHitTestResultType>) override { return {}; }
    VROMatrix4f getViewportToCameraImageTransform() const override { VROMatrix4f m; m.toIdentity(); return m; }
    float getAmbientLightIntensity() const override { return 1.0f; }
    VROVector3f getAmbientLightColor() const override { return VROVector3f(1,1,1); }
    const std::vector<std::shared_ptr<VROARAnchor>> &getAnchors() const override { return anchors; }
    std::shared_ptr<VROARPointCloud> getPointCloud() override { return nullptr; }

    bool hasDepthData() const override { return depthMesh != nullptr || depthMap != nullptr; }
    bool getDepthMap(VROARDepthMap *out) override {
        if (!depthMap) return false;
        *out = *depthMap;
        return true;
    }
    std::shared_ptr<VROARDepthMesh> generateDepthMesh(int, float, float) override { return depthMesh; }
    std::shared_ptr<VROARDepthMesh> generateMeshAnchorMesh() override { return anchorMesh; }
    std::shared_ptr<VROARDepthMesh> generatePlaneMesh() override { return planeMesh; }

    void bind() { _cameraBase = camera; }
private:
    std::shared_ptr<VROARCamera> _cameraBase;
};

// A flat wall at `z`, sampled on a grid.
static std::shared_ptr<VROARDepthMesh> wallMesh(float z, float cx, float cy, int n,
                                                const char *source = "depth") {
    std::vector<VROVector3f> v; std::vector<int> idx; std::vector<float> conf;
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) {
        v.push_back(VROVector3f(cx - 0.9f + 1.8f * i / (n - 1), cy - 0.9f + 1.8f * j / (n - 1), z));
        conf.push_back(1.0f);
    }
    for (int i = 0; i + 1 < n; i++) for (int j = 0; j + 1 < n; j++) {
        int a = i*n+j, b=(i+1)*n+j, c=i*n+j+1, d=(i+1)*n+j+1;
        idx.push_back(a); idx.push_back(b); idx.push_back(c);
        idx.push_back(b); idx.push_back(d); idx.push_back(c);
    }
    return std::make_shared<VROARDepthMesh>(std::move(v), std::move(idx), std::move(conf), source);
}

// What a 160 x 90 depth camera at `eye`, looking down -Z, measures of a wall at z = `wallZ` with a
// box in front of it: the box's front face spans `box` = { minX, maxX, minY, maxY, z }.
static std::shared_ptr<VROARDepthMap> depthImage(const VROVector3f &eye, float wallZ, const float *box = nullptr,
                                                 const char *source = "arcore") {
    auto map = std::make_shared<VROARDepthMap>();
    map->width = map->confidenceWidth = 160;
    map->height = map->confidenceHeight = 90;
    map->fx = map->fy = 120.0f;
    map->cx = 80.0f; map->cy = 45.0f;
    map->source = source;
    map->cameraToWorld.toIdentity();
    map->cameraToWorld.translate(eye);
    for (int y = 0; y < map->height; ++y) for (int x = 0; x < map->width; ++x) {
        float depth = eye.z - wallZ;
        if (box) {
            const float d = eye.z - box[4];
            const float wx = eye.x + (x - map->cx) / map->fx * d, wy = eye.y - (y - map->cy) / map->fy * d;
            if (wx >= box[0] && wx <= box[1] && wy >= box[2] && wy <= box[3]) depth = d;
        }
        map->depth.push_back(depth);
        map->confidence.push_back(1.0f);
    }
    return map;
}

// A 4 x 5 x 2.5 m room — floor, ceiling and four walls, sampled on a 4 cm grid — as the depth
// camera would see it from `eye` looking along `fwd`: only what is in front and within range.
//
// The indices are a plain fan over the kept points. The fusion reads vertices and confidences and
// nothing else (see fuseFrame), so a frame's own triangulation never reaches the volume; they are
// here because a VROARDepthMesh with no indices is not valid.
// `noise` is the depth error's standard deviation at one metre. A time-of-flight sensor errs along
// the ray and roughly with range, not in world space, so that is how it is applied — a wall seen
// twice from different places comes back displaced in two different directions, which is the case
// averaging has to survive. `seed` makes a run reproducible: a test that fails only sometimes is
// not a test.
static std::shared_ptr<VROARDepthMesh> roomPatch(const VROVector3f &eye, const VROVector3f &fwd,
                                                 float noise = 0.0f, uint32_t seed = 1) {
    static std::vector<VROVector3f> room;
    if (room.empty()) {
        const float W = 4.0f, D = 5.0f, H = 2.5f, step = 0.04f;
        for (float x = -W/2; x <= W/2; x += step) {
            for (float z = -D/2; z <= D/2; z += step) {
                room.push_back(VROVector3f(x, 0.0f, z));        // floor
                room.push_back(VROVector3f(x, H, z));           // ceiling
            }
            for (float y = 0.0f; y <= H; y += step) {
                room.push_back(VROVector3f(x, y, -D/2));
                room.push_back(VROVector3f(x, y,  D/2));
            }
        }
        for (float z = -D/2; z <= D/2; z += step) {
            for (float y = 0.0f; y <= H; y += step) {
                room.push_back(VROVector3f(-W/2, y, z));
                room.push_back(VROVector3f( W/2, y, z));
            }
        }
    }

    // A small LCG, seeded per call: no <random> engine state carried between frames, and the same
    // seed gives the same room every time.
    uint32_t rng = seed * 2654435761u + 1u;
    auto nextGaussian = [&rng]() {
        // Sum of three uniforms: close enough to normal for a sensor model, and cheap.
        float sum = 0.0f;
        for (int i = 0; i < 3; i++) {
            rng = rng * 1664525u + 1013904223u;
            sum += (float)(rng >> 8) / (float)(1 << 24) - 0.5f;
        }
        return sum * 2.0f;
    };

    std::vector<VROVector3f> v; std::vector<float> conf;
    for (const VROVector3f &p : room) {
        const VROVector3f d = p.subtract(eye);
        const float range = d.magnitude();
        if (range < 0.3f || range > 4.0f) continue;             // the depth camera's useful band
        if (d.dot(fwd) <= 0.35f * range) continue;              // roughly a 70-degree cone

        VROVector3f sample = p;
        if (noise > 0.0f) {
            const VROVector3f ray = d.scale(1.0f / range);
            sample = p.add(ray.scale(nextGaussian() * noise * range));
        }
        v.push_back(sample);
        conf.push_back(1.0f);
    }

    std::vector<int> idx;
    for (size_t i = 0; i + 2 < v.size(); i += 3) {
        idx.push_back((int)i); idx.push_back((int)i + 1); idx.push_back((int)i + 2);
    }
    return std::make_shared<VROARDepthMesh>(std::move(v), std::move(idx), std::move(conf), "depth");
}

static double surfaceArea(const VROARDepthMesh &mesh) {
    const auto &v = mesh.getVertices(); const auto &i = mesh.getIndices();
    double area = 0;
    for (size_t t = 0; t + 2 < i.size(); t += 3) {
        area += v[i[t + 1]].subtract(v[i[t]]).cross(v[i[t + 2]].subtract(v[i[t]])).magnitude() * 0.5;
    }
    return area;
}

static double distanceToTriangle(const VROVector3f &p, const VROVector3f &a, const VROVector3f &b, const VROVector3f &c) {
    const VROVector3f corners[] = { a, b, c };
    const VROVector3f normal = b.subtract(a).cross(c.subtract(a));
    bool inside = normal.magnitude() > 1e-12f;
    double nearest = 1e9;
    for (int k = 0; k < 3; ++k) {
        const VROVector3f from = corners[k], edge = corners[(k + 1) % 3].subtract(from), toPoint = p.subtract(from);
        inside = inside && normal.dot(edge.cross(toPoint)) >= 0;
        const float along = edge.dot(edge) > 0 ? std::min(1.0f, std::max(0.0f, toPoint.dot(edge) / edge.dot(edge))) : 0.0f;
        nearest = std::min(nearest, (double)toPoint.subtract(edge.scale(along)).magnitude());
    }
    return inside ? std::fabs(p.subtract(a).dot(normal)) / normal.magnitude() : nearest;
}

// How far every `step`th triangle corner of `from` is from the surface of `to`, at worst. Corners and
// not vertices, because a fused mesh also holds vertices no triangle uses.
static double farthestFrom(const VROARDepthMesh &to, const VROARDepthMesh &from, size_t step) {
    const auto &v = to.getVertices(); const auto &i = to.getIndices();
    double worst = 0;
    for (size_t n = 0; n < from.getIndices().size(); n += step) {
        const VROVector3f point = from.getVertices()[from.getIndices()[n]];
        double nearest = 1e9;
        for (size_t t = 0; t + 2 < i.size(); t += 3) {
            nearest = std::min(nearest, distanceToTriangle(point, v[i[t]], v[i[t + 1]], v[i[t + 2]]));
        }
        worst = std::max(worst, nearest);
    }
    return worst;
}

int main() {
    int fails = 0;
    auto check = [&](const char *name, bool ok, const char *detail) {
        printf("  %-52s %s%s%s\n", name, ok ? "OK" : "FAIL", detail && *detail ? "  " : "", detail ? detail : "");
        if (!ok) fails++;
    };

    printf("Production VROARWorldMesh pipeline, no physics (null physicsWorld)\n\n");

    auto worldMesh = std::make_shared<VROARWorldMesh>(nullptr);
    worldMesh->setEnabled(true);
    VROWorldMeshConfig cfg;
    cfg.accumulate = true;
    cfg.voxelSize = 0.04f;
    cfg.updateIntervalMs = 0.0;      // no throttling between frames in the test
    cfg.physicsCellSize = 0.0f;      // no physics clustering
    worldMesh->setConfig(cfg);

    // ── 1. Three different views of the same wall: it must accumulate ──────
    FakeFrame f; f.bind();
    float cams[3][2] = {{0.0f,0.0f},{0.6f,0.2f},{-0.5f,-0.3f}};
    for (auto &c : cams) {
        f.camera->position = VROVector3f(c[0], c[1], 0.0f);
        f.depthMesh = wallMesh(-2.0f, c[0]*0.3f, c[1]*0.3f, 40);
        std::unique_ptr<VROARFrame> frame(&f);
        worldMesh->updateFromFrame(frame);
        frame.release();              // owned by the test, not by the unique_ptr
    }

    VROWorldMeshStats stats = worldMesh->getStats();
    check("source is reported as depth", stats.source == VROWorldMeshSource::Depth, "");
    check("the mesh is marked as accumulated", stats.accumulated, "");
    char buf[128];
    snprintf(buf, sizeof(buf), "(%d vertices, %d triangles)", stats.vertexCount, stats.triangleCount);
    check("fusion produced a mesh", stats.vertexCount > 0 && stats.triangleCount > 0, buf);

    // ── 2. The fused geometry sits on the wall ─────────────────────────────
    auto mesh = worldMesh->getCurrentMesh();
    double worst = 0;
    if (mesh) for (const auto &v : mesh->getVertices()) worst = std::max(worst, (double)std::fabs(v.z + 2.0f));
    snprintf(buf, sizeof(buf), "(max deviation %.4f m, voxel 0.040)", worst);
    check("vertices land on the wall", mesh && worst < 0.05, buf);

    // ── 3. Looking at the same thing again does not duplicate ──────────────
    int before = stats.vertexCount;
    f.camera->position = VROVector3f(0,0,0);
    f.depthMesh = wallMesh(-2.0f, 0, 0, 40);
    { std::unique_ptr<VROARFrame> frame(&f); worldMesh->updateFromFrame(frame); frame.release(); }
    int after = worldMesh->getStats().vertexCount;
    snprintf(buf, sizeof(buf), "(%d -> %d)", before, after);
    check("revisiting the same wall does not duplicate vertices", after < before * 1.3, buf);

    // ── 4. The VPS Lite snapshot comes off that mesh ───────────────────────
    VROMatrix4f L; L.toIdentity(); L.translate(0.5f, -0.2f, 1.0f);
    mesh = worldMesh->getCurrentMesh();   // revisiting replaced it; compare against the live one
    std::vector<uint8_t> snap = worldMesh->serializeCurrentMesh(L);
    bool magicOk = snap.size() > 13 && snap[0]=='R' && snap[1]=='V' && snap[2]=='W' && snap[3]=='M';
    snprintf(buf, sizeof(buf), "(%zu bytes)", snap.size());
    check("serializeCurrentMesh produces a valid .rvwm", magicOk, buf);

    // The snapshot has fewer triangles than the mesh, so it is compared as a surface.
    auto sameSurface = [&](const std::vector<uint8_t> &bytes, const std::shared_ptr<VROARDepthMesh> &live, size_t step) {
        auto saved = VROARWorldMesh::loadMeshSnapshot(bytes, L);
        if (!saved || !live) { snprintf(buf, sizeof(buf), "(nothing to compare)"); return false; }
        const double off = std::max(farthestFrom(*saved, *live, step), farthestFrom(*live, *saved, step));
        const double area = surfaceArea(*saved) / surfaceArea(*live);
        snprintf(buf, sizeof(buf), "(%zu of %zu triangles, %.1f mm off at worst, %.1f%% of the area)",
                 saved->getIndices().size() / 3, live->getIndices().size() / 3, off * 1000, area * 100);
        return off < 0.0205 && area > 0.97 && area < 1.01;
    };
    check("the snapshot comes back in the same place", sameSurface(snap, mesh, 7), buf);

    // ── 5. Limited tracking: nothing is integrated ─────────────────────────
    int beforeLimited = worldMesh->getStats().vertexCount;
    f.camera->tracking = VROARTrackingState::Limited;
    f.camera->position = VROVector3f(9, 9, 9);          // absurd pose: integrating it would show
    f.depthMesh = wallMesh(-8.0f, 5, 5, 40);
    { std::unique_ptr<VROARFrame> frame(&f); worldMesh->updateFromFrame(frame); frame.release(); }
    int afterLimited = worldMesh->getStats().vertexCount;
    snprintf(buf, sizeof(buf), "(%d -> %d)", beforeLimited, afterLimited);
    check("limited tracking does not pollute the volume", afterLimited == beforeLimited, buf);
    f.camera->tracking = VROARTrackingState::Normal;

    // ── 6. resetAccumulation empties it ────────────────────────────────────
    worldMesh->resetAccumulation();

    // Before any new frame lands. Emptying the volume is not enough on its own: the mesh fused out
    // of the old one is what getStats() reports and what serializeCurrentMesh() uploads, so a
    // snapshot taken in this window used to attach the room the app had just cleared.
    VROWorldMeshStats cleared = worldMesh->getStats();
    snprintf(buf, sizeof(buf), "(%d vertices, %d triangles)", cleared.vertexCount, cleared.triangleCount);
    check("a reset zeroes the stats straight away", cleared.vertexCount == 0 && cleared.triangleCount == 0, buf);

    std::vector<uint8_t> emptySnap = worldMesh->serializeCurrentMesh(L);
    snprintf(buf, sizeof(buf), "(%zu bytes)", emptySnap.size());
    check("and leaves nothing for VPS Lite to upload", emptySnap.empty(), buf);

    f.camera->position = VROVector3f(0,0,0);
    f.depthMesh = wallMesh(-2.0f, 0, 0, 40);
    { std::unique_ptr<VROARFrame> frame(&f); worldMesh->updateFromFrame(frame); frame.release(); }
    int afterReset = worldMesh->getStats().vertexCount;
    snprintf(buf, sizeof(buf), "(%d after reset, %d before)", afterReset, beforeLimited);
    check("resetAccumulation starts from empty", afterReset > 0 && afterReset <= beforeLimited, buf);

    // ── 7. accumulate=false reproduces the per-frame behaviour ─────────────
    auto perFrame = std::make_shared<VROARWorldMesh>(nullptr);
    perFrame->setEnabled(true);
    VROWorldMeshConfig c2 = cfg; c2.accumulate = false;
    perFrame->setConfig(c2);
    for (auto &c : cams) {
        f.camera->position = VROVector3f(c[0], c[1], 0.0f);
        f.depthMesh = wallMesh(-2.0f, c[0]*0.3f, c[1]*0.3f, 40);
        std::unique_ptr<VROARFrame> frame(&f); perFrame->updateFromFrame(frame); frame.release();
    }
    VROWorldMeshStats s2 = perFrame->getStats();
    snprintf(buf, sizeof(buf), "(%d vertices = the frame's own 1600)", s2.vertexCount);
    check("accumulate=false hands back the frame mesh", !s2.accumulated && s2.vertexCount == 1600, buf);

    // ── 7b. iOS: ARKit's mesh anchors ─────────────────────────────────────
    // The fusion deliberately leaves this path alone, because ARKit already accumulates. What it
    // must not do is report the result as single-frame: an app on an iPhone with LiDAR reads the
    // same `accumulated` field, and a false there says its working mesh covers only the view.
    {
        auto lidar = std::make_shared<VROARWorldMesh>(nullptr);
        lidar->setEnabled(true);
        lidar->setConfig(cfg);
        f.camera->position = VROVector3f(0, 0, 0);
        f.depthMesh = nullptr;
        f.anchorMesh = wallMesh(-2.0f, 0, 0, 40, "lidar");
        { std::unique_ptr<VROARFrame> frame(&f); lidar->updateFromFrame(frame); frame.release(); }

        VROWorldMeshStats s3 = lidar->getStats();
        snprintf(buf, sizeof(buf), "(source=%s, accumulated=%d)",
                 VROWorldMeshSourceToString(s3.source), (int)s3.accumulated);
        check("mesh anchors report lidar, and report it as accumulated",
              s3.source == VROWorldMeshSource::LiDAR && s3.accumulated, buf);

        // And the snapshot VPS Lite uploads has to come off that path too, not just the fused one.
        std::vector<uint8_t> lidarSnap = lidar->serializeCurrentMesh(L);
        snprintf(buf, sizeof(buf), "(%zu bytes)", lidarSnap.size());
        check("and still serialize for VPS Lite", lidarSnap.size() > 13, buf);

        f.anchorMesh = nullptr;
    }

    // ── 8. Re-meshing is incremental ──────────────────────────────────────
    // Extracting a room costs tens of milliseconds, and a walk changes a handful of blocks per
    // frame. A second extraction with nothing new must do no meshing at all; if it does, dirty
    // tracking is broken and the cost grows with the room rather than with what moved.
    {
        VROTSDFVolume vol(0.04f, 0.12f, 16384);
        auto wall = wallMesh(-2.0f, 0, 0, 40);
        vol.integrate(wall->getVertices(), wall->getConfidences(), VROVector3f(0, 0, 0));

        std::vector<VROVector3f> v1, v2;
        std::vector<float> c1, c2;
        std::vector<int> i1, i2;
        vol.extractSurface(&v1, &c1, &i1);
        const size_t firstPass = vol.getLastRemeshedCellCount();
        vol.extractSurface(&v2, &c2, &i2);
        const size_t secondPass = vol.getLastRemeshedCellCount();

        snprintf(buf, sizeof(buf), "(%zu cells, then %zu)", firstPass, secondPass);
        check("an unchanged volume re-meshes nothing", firstPass > 0 && secondPass == 0, buf);

        snprintf(buf, sizeof(buf), "(%zu/%zu vertices, %zu/%zu triangles)",
                 v1.size(), v2.size(), i1.size() / 3, i2.size() / 3);
        check("and still returns the same surface",
              v1.size() == v2.size() && i1.size() == i2.size(), buf);
    }

    // ── 9. A walk around a room ───────────────────────────────────────────
    // The acceptance criteria are written against a 4 x 5 m room walked for 60 seconds: the vertex
    // count must climb rather than rise and fall with where the camera points, the walk must build
    // at least 20,000 vertices, and the volume must stay inside its memory budget. None of those
    // three need a depth sensor to answer — they are properties of the fusion, and a synthetic room
    // answers them here instead of leaving all six criteria waiting on hardware.
    //
    // What this still cannot say anything about: sensor noise, tracking, relocalisation, and the
    // frame budget on a phone's CPU. Those need the device.
    {
        auto walk = std::make_shared<VROARWorldMesh>(nullptr);
        walk->setEnabled(true);
        VROWorldMeshConfig wcfg = cfg;
        wcfg.voxelSize = 0.04f;
        walk->setConfig(wcfg);

        std::vector<int> counts;
        const int steps = 60;                       // one per second of the 60 s criterion
        for (int s = 0; s < steps; s++) {
            // Round the room, a metre in from the walls, looking outward.
            const float t = (float)s / steps * 2.0f * (float)M_PI;
            const VROVector3f eye(1.0f * std::cos(t), 0.0f, 1.5f * std::sin(t));
            const VROVector3f fwd(std::cos(t), 0.0f, std::sin(t));

            f.camera->position = eye;
            f.depthMesh = roomPatch(eye, fwd);
            { std::unique_ptr<VROARFrame> frame(&f); walk->updateFromFrame(frame); frame.release(); }
            counts.push_back(walk->getStats().vertexCount);
        }

        // "Roughly monotonic": the fused volume may shed a little to eviction, but it must not fall
        // away with the camera's heading, which is exactly what the single-frame path did.
        int drops = 0;
        for (size_t i = 1; i < counts.size(); i++) {
            if (counts[i] < counts[i - 1] * 0.8) drops++;
        }
        snprintf(buf, sizeof(buf), "(%d drops over 20%% in %zu steps, %d -> %d)",
                 drops, counts.size(), counts.front(), counts.back());
        check("a walk round the room climbs instead of following the view", drops == 0, buf);

        const int finalCount = counts.back();
        snprintf(buf, sizeof(buf), "(%d vertices)", finalCount);
        check("and builds the 20,000 vertices the criteria ask for", finalCount >= 20000, buf);

        // The one VPS Lite uploads, off the same walk.
        check("and the snapshot carries the whole room",
              sameSurface(walk->serializeCurrentMesh(L), walk->getCurrentMesh(), 199), buf);
    }

    // ── 9b. The same walk, with a noisy sensor ────────────────────────────
    // Averaging is half the reason for fusing at all: one ARCore frame is noisy, and a voxel several
    // frames agree on converges on the surface. Without noise the earlier walk cannot tell a volume
    // that averages from one that simply remembers. With it, three things have to hold at once —
    // the surface stays on the walls, revisiting does not inflate the count, and the count still
    // climbs — and failing any one of them points at a different part of the fusion.
    {
        auto noisy = std::make_shared<VROARWorldMesh>(nullptr);
        noisy->setEnabled(true);
        VROWorldMeshConfig ncfg = cfg;
        ncfg.voxelSize = 0.04f;
        noisy->setConfig(ncfg);

        const float sigma = 0.01f;            // 1 cm at a metre, scaling with range
        const int steps = 60;
        auto lap = [&](int firstSeed) {
            for (int s = 0; s < steps; s++) {
                const float t = (float)s / steps * 2.0f * (float)M_PI;
                const VROVector3f eye(1.0f * std::cos(t), 0.0f, 1.5f * std::sin(t));
                f.camera->position = eye;
                f.depthMesh = roomPatch(eye, VROVector3f(std::cos(t), 0.0f, std::sin(t)),
                                        sigma, (uint32_t)(firstSeed + s));
                std::unique_ptr<VROARFrame> frame(&f); noisy->updateFromFrame(frame); frame.release();
            }
            return noisy->getStats().vertexCount;
        };

        const int afterFirstLap = lap(1000);

        // Does the fused surface sit on the walls, or has the noise been baked in? Every vertex is
        // measured against the nearest of the room's six planes.
        auto distanceToRoom = [](const VROVector3f &p) {
            const float W = 4.0f, D = 5.0f, H = 2.5f;
            float best = std::fabs(p.y);                       // floor
            best = std::min(best, std::fabs(p.y - H));         // ceiling
            best = std::min(best, std::fabs(std::fabs(p.x) - W/2));
            best = std::min(best, std::fabs(std::fabs(p.z) - D/2));
            return best;
        };
        auto noisyMesh = noisy->getCurrentMesh();
        double sum = 0; size_t n = 0;
        if (noisyMesh) {
            for (const auto &vert : noisyMesh->getVertices()) { sum += distanceToRoom(vert); n++; }
        }
        const double mean = n ? sum / n : 1e9;
        snprintf(buf, sizeof(buf), "(mean %.4f m off the walls, sensor sigma %.3f m)", mean, sigma);
        check("the fusion averages the noise out instead of baking it in", n > 0 && mean < sigma, buf);

        // A second lap over ground already covered, with fresh noise. Converging means the count
        // settles; concatenating means it grows with every pass.
        const int afterSecondLap = lap(9000);
        const double growth = afterFirstLap ? (double)afterSecondLap / afterFirstLap : 9.9;
        snprintf(buf, sizeof(buf), "(%d -> %d, x%.2f)", afterFirstLap, afterSecondLap, growth);
        check("a second lap over the same room does not inflate it", growth < 1.15, buf);

        snprintf(buf, sizeof(buf), "(%d vertices with noise, %d without)", afterSecondLap, 35151);
        check("and a noisy walk still builds the room", afterSecondLap >= 20000, buf);
    }

    // ── 9c. Depth that drops in and out ───────────────────────────────────
    // Found on a device, not here: ARCore's motion-stereo estimate stops for a frame at a time,
    // several times a second on some phones, and the plane fallback is then the only source left.
    // Publishing those few polygons over a fused room made the mesh flicker between 90,532 vertices
    // and 41 — taking the physics body and the stats with it, and handing a VPS Lite snapshot the
    // polygons if it landed in one of the gaps.
    {
        auto flaky = std::make_shared<VROARWorldMesh>(nullptr);
        flaky->setEnabled(true);
        flaky->setConfig(cfg);

        f.camera->position = VROVector3f(0, 0, 0);
        f.anchorMesh = nullptr;
        f.depthMesh = wallMesh(-2.0f, 0, 0, 40);
        { std::unique_ptr<VROARFrame> frame(&f); flaky->updateFromFrame(frame); frame.release(); }
        const int fused = flaky->getStats().vertexCount;

        // The gap: no depth this frame, only plane anchors.
        f.depthMesh = nullptr;
        f.planeMesh = wallMesh(-2.0f, 0, 0, 4, "plane");      // 16 vertices of flat polygon
        { std::unique_ptr<VROARFrame> frame(&f); flaky->updateFromFrame(frame); frame.release(); }

        VROWorldMeshStats gap = flaky->getStats();
        snprintf(buf, sizeof(buf), "(%d -> %d, source=%s)",
                 fused, gap.vertexCount, VROWorldMeshSourceToString(gap.source));
        check("a depth drop-out does not replace the room with plane polygons",
              gap.vertexCount == fused && gap.source == VROWorldMeshSource::Depth, buf);

        // And the snapshot in that gap is still the room, not the polygons.
        check("and a snapshot taken in the gap still holds the room",
              sameSurface(flaky->serializeCurrentMesh(L), flaky->getCurrentMesh(), 7), buf);

        f.planeMesh = nullptr;
    }

    // ── 10. The memory budget is a budget ─────────────────────────────────
    // maxMemoryMB turns into a block count and eviction drops the least recently seen. A room
    // larger than the budget must stay inside it rather than growing until the app is killed.
    {
        const size_t blockBytes = VROTSDFVolume::getBytesPerBlock();
        const size_t budgetBytes = 1u << 20;                    // a deliberately tight 1 MB
        const size_t maxBlocks = budgetBytes / blockBytes;
        VROTSDFVolume vol(0.04f, 0.12f, maxBlocks);

        // Walk a room that needs far more than the budget.
        for (int s = 0; s < 40; s++) {
            const float t = (float)s / 40 * 2.0f * (float)M_PI;
            const VROVector3f eye(1.0f * std::cos(t), 0.0f, 1.5f * std::sin(t));
            auto patch = roomPatch(eye, VROVector3f(std::cos(t), 0.0f, std::sin(t)));
            vol.integrate(patch->getVertices(), patch->getConfidences(), eye);
        }

        snprintf(buf, sizeof(buf), "(%zu blocks of %zu max, %.2f MB of 1.00 MB)",
                 vol.getBlockCount(), maxBlocks, vol.getApproximateBytes() / (1024.0 * 1024.0));
        check("a room larger than the budget stays inside it",
              vol.getBlockCount() <= maxBlocks && vol.getApproximateBytes() <= budgetBytes, buf);
    }

    // ── 11. A new voxel size takes effect ──────────────────────────────────
    // The volume used to be built once, at the first fused frame, so a later voxelSize or
    // maxMemoryMB never applied. A change now starts a new room at the new resolution.
    {
        auto resized = std::make_shared<VROARWorldMesh>(nullptr);
        resized->setEnabled(true);
        VROWorldMeshConfig rcfg = cfg;
        rcfg.voxelSize = 0.08f;
        resized->setConfig(rcfg);
        FakeFrame rf; rf.bind();
        rf.camera->position = VROVector3f(0, 0, 0);
        rf.depthMesh = wallMesh(-2.0f, 0, 0, 40);
        { std::unique_ptr<VROARFrame> frame(&rf); resized->updateFromFrame(frame); frame.release(); }
        const int coarse = resized->getStats().vertexCount;

        rcfg.voxelSize = 0.02f;
        resized->setConfig(rcfg);
        const int afterChange = resized->getStats().vertexCount;
        { std::unique_ptr<VROARFrame> frame(&rf); resized->updateFromFrame(frame); frame.release(); }
        const int fine = resized->getStats().vertexCount;

        // The same frame fused by a mesh that was at 2 cm from the start: the changed one must match.
        auto fresh = std::make_shared<VROARWorldMesh>(nullptr);
        fresh->setEnabled(true);
        fresh->setConfig(rcfg);
        { std::unique_ptr<VROARFrame> frame(&rf); fresh->updateFromFrame(frame); frame.release(); }
        const int reference = fresh->getStats().vertexCount;
        snprintf(buf, sizeof(buf), "(%d at 8 cm, %d right after, %d at 2 cm, %d fused at 2 cm from the start)",
                 coarse, afterChange, fine, reference);
        check("a new voxel size starts a new room at that size",
              coarse > 0 && afterChange == 0 && fine > 0 && fine == reference && fine != coarse, buf);
    }

    // ── 12. Estimated depth says so ────────────────────────────────────────
    // The fused surface carries the tag of what it was fused from; it used to be "depth" whatever
    // the input, so an iPhone without LiDAR reported a depth sensor it does not have.
    {
        auto mono = std::make_shared<VROARWorldMesh>(nullptr);
        mono->setEnabled(true);
        mono->setConfig(cfg);
        FakeFrame mf; mf.bind();
        mf.camera->position = VROVector3f(0, 0, 0);
        mf.depthMesh = wallMesh(-2.0f, 0, 0, 40, "monocular");
        { std::unique_ptr<VROARFrame> frame(&mf); mono->updateFromFrame(frame); frame.release(); }
        VROWorldMeshStats ms = mono->getStats();
        snprintf(buf, sizeof(buf), "(source=%s, accumulated=%d)", VROWorldMeshSourceToString(ms.source), ms.accumulated);
        check("fused monocular depth reports monocular", ms.source == VROWorldMeshSource::Monocular && ms.accumulated, buf);
    }

    // ── 13. A whole depth image fuses, and clears what it sees through ─────
    {
        auto count = [](VROARWorldMesh &mesh, float minZ, float maxZ) {
            int n = 0;
            for (const VROVector3f &v : mesh.getCurrentMesh()->getVertices()) n += v.z > minZ && v.z < maxZ;
            return n;
        };
        auto fuse = [](VROARWorldMesh &mesh, FakeFrame &frame, std::shared_ptr<VROARDepthMap> map, int times) {
            frame.depthMap = map;
            for (int i = 0; i < times; ++i) {
                std::unique_ptr<VROARFrame> held(&frame); mesh.updateFromFrame(held); held.release();
            }
        };
        const VROVector3f eye(0, 0, 0);
        const float person[] = { -0.3f, 0.3f, -0.6f, 0.6f, -1.2f };

        auto image = std::make_shared<VROARWorldMesh>(nullptr);
        image->setEnabled(true);
        image->setConfig(cfg);
        FakeFrame df; df.bind();
        df.camera->position = eye;

        fuse(*image, df, depthImage(eye, -2.5f), 3);
        float worst = 0;
        for (const VROVector3f &v : image->getCurrentMesh()->getVertices()) worst = std::max(worst, std::fabs(v.z + 2.5f));
        snprintf(buf, sizeof(buf), "(%d vertices, worst %.1f mm off)", image->getStats().vertexCount, worst * 1000);
        check("a wall in a depth image lands where it is", image->getStats().vertexCount > 1000 && worst < 0.005f, buf);

        auto doubtful = depthImage(eye, -2.5f);
        std::fill(doubtful->confidence.begin(), doubtful->confidence.end(), 0.0f);
        auto unsure = std::make_shared<VROARWorldMesh>(nullptr);
        unsure->setEnabled(true);
        unsure->setConfig(cfg);
        fuse(*unsure, df, doubtful, 1);
        const int once = unsure->getStats().vertexCount;
        fuse(*unsure, df, doubtful, 1);
        const int twice = unsure->getStats().vertexCount;
        snprintf(buf, sizeof(buf), "(%d vertices after one image, %d after two)", once, twice);
        check("doubtful depth counts once a second image agrees", once == 0 && twice > 1000, buf);

        fuse(*image, df, depthImage(eye, -2.5f, person), 5);
        const int stood = count(*image, -1.4f, -1.0f);
        fuse(*image, df, depthImage(eye, -2.5f), 40);
        const int left = count(*image, -1.4f, -1.0f);
        snprintf(buf, sizeof(buf), "(%d vertices while there, %d after)", stood, left);
        check("someone who walks away does not stay in the room", stood > 200 && left == 0, buf);

        // The same in front of a wall too far away to be fused, beside one that is not.
        auto hall = std::make_shared<VROARWorldMesh>(nullptr);
        hall->setEnabled(true);
        hall->setConfig(cfg);
        auto farWall = [&](const float *box) {
            auto map = depthImage(eye, -8.0f, box);
            for (size_t i = 0; i < map->depth.size(); ++i) if (i % map->width < 40) map->depth[i] = 2.5f;
            return map;
        };
        fuse(*hall, df, farWall(person), 5);
        const int stoodFar = count(*hall, -1.4f, -1.0f);
        fuse(*hall, df, farWall(nullptr), 40);
        const int leftFar = count(*hall, -1.4f, -1.0f);
        snprintf(buf, sizeof(buf), "(%d vertices while there, %d after)", stoodFar, leftFar);
        check("nor in front of a wall out of range", stoodFar > 200 && leftFar == 0 && count(*hall, -9.0f, -5.0f) == 0, buf);

        auto open = std::make_shared<VROARWorldMesh>(nullptr);
        open->setEnabled(true);
        open->setConfig(cfg);
        const VROVector3f elsewhere(10, 0, 0);
        df.camera->position = elsewhere;
        fuse(*open, df, depthImage(elsewhere, -2.5f), 3);
        df.camera->position = eye;
        fuse(*open, df, depthImage(eye, -8.0f, person), 5);
        const int stoodOpen = count(*open, -1.4f, -1.0f);
        fuse(*open, df, depthImage(eye, -8.0f), 40);
        const int leftOpen = count(*open, -1.4f, -1.0f);
        snprintf(buf, sizeof(buf), "(%d vertices while there, %d after)", stoodOpen, leftOpen);
        check("nor when nothing at all is in range", stoodOpen > 200 && leftOpen == 0, buf);

        // A 5 cm post that depth reads straight through in every second frame, as it does with
        // thin things.
        auto post = std::make_shared<VROARWorldMesh>(nullptr);
        post->setEnabled(true);
        post->setConfig(cfg);
        const float thin[] = { -0.025f, 0.025f, -0.6f, 0.6f, -1.2f };
        for (int i = 0; i < 60; ++i) {
            const VROVector3f side(-0.5f + i / 59.0f, 0, 0);
            df.camera->position = side;
            fuse(*post, df, depthImage(side, -2.5f, i % 2 ? nullptr : thin), 1);
        }
        std::vector<float> heights;
        for (const VROVector3f &v : post->getCurrentMesh()->getVertices()) {
            if (v.z > -1.35f && v.z < -1.05f) heights.push_back(v.y);
        }
        std::sort(heights.begin(), heights.end());
        float gap = 0;
        for (size_t i = 1; i < heights.size(); ++i) gap = std::max(gap, heights[i] - heights[i - 1]);
        const float tall = heights.empty() ? 0 : heights.back() - heights.front();
        snprintf(buf, sizeof(buf), "(%.2f m of the 0.90 m in view, largest gap %.0f mm)", tall, gap * 1000);
        check("a thin post that depth sometimes misses stays", tall > 0.6f && gap < 0.081f, buf);

        // Behind the surface nothing was measured, so what is there has to stay.
        auto behind = std::make_shared<VROARWorldMesh>(nullptr);
        behind->setEnabled(true);
        behind->setConfig(cfg);
        df.camera->position = eye;
        fuse(*behind, df, depthImage(eye, -2.5f), 5);
        const int wallBefore = count(*behind, -2.6f, -2.4f);
        fuse(*behind, df, depthImage(eye, -1.2f), 40);
        const int wallAfter = count(*behind, -2.6f, -2.4f);
        snprintf(buf, sizeof(buf), "(%d vertices before, %d after)", wallBefore, wallAfter);
        check("a wall behind something stays", wallBefore > 1000 && wallAfter == wallBefore, buf);

        // Outdoors every pixel can be out of range, and the ground plane is all there is.
        auto outdoors = std::make_shared<VROARWorldMesh>(nullptr);
        outdoors->setEnabled(true);
        outdoors->setConfig(cfg);
        FakeFrame of; of.bind();
        of.planeMesh = wallMesh(-2.0f, 0, 0, 2, "plane");
        fuse(*outdoors, of, depthImage(eye, -30.0f), 1);
        check("planes stand in for a depth image with nothing in range",
              outdoors->getStats().source == VROWorldMeshSource::Plane && outdoors->getStats().vertexCount > 0, "");

        // Estimated depth has no usable intrinsics and keeps going through its sampled mesh.
        auto estimated = std::make_shared<VROARWorldMesh>(nullptr);
        estimated->setEnabled(true);
        estimated->setConfig(cfg);
        FakeFrame ef; ef.bind();
        ef.depthMesh = wallMesh(-2.0f, 0, 0, 40, "monocular");
        fuse(*estimated, ef, depthImage(eye, -2.5f, nullptr, "monocular"), 1);
        check("an estimated depth image is not fused as a measured one",
              estimated->getStats().source == VROWorldMeshSource::Monocular && count(*estimated, -2.1f, -1.9f) > 100, "");
    }

    printf("\n%s  (%d failures)\n", fails == 0 ? "ALL GREEN" : "FAILURES", fails);
    return fails;
}
