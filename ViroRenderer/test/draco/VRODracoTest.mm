//
//  VRODracoTest.mm
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//
// KHR_draco_mesh_compression on the host: the shipping parser, decode pass and glTF loader over the
// Khronos sample models, small meshes written here, and damaged files. Run it with
// scripts/run-gltf-draco-test.sh, which builds it with AddressSanitizer.
#define TINYGLTF_NO_STB_IMAGE_WRITE 1
#define TINYGLTF_NO_STB_IMAGE 1

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>
#include <sanitizer/allocator_interface.h>
#include <unistd.h>

#include "tiny_gltf.h"
#include "VROGLTFDraco.h"
#include "VROGLTFLoader.h"
#include "VROGeometry.h"
#include "VROGeometryElement.h"
#include "VROGeometrySource.h"
#include "VRONode.h"
#include "VROThreadRestricted.h"
#include "VRODracoTestStubs.h"

static int sFails = 0;
static void check(const std::string &name, bool ok) {
    printf("  %-88s %s\n", name.c_str(), ok ? "OK" : "FAIL");
    if (!ok) sFails++;
}

#pragma mark - Reading models

typedef std::array<float, 4> Vec;

// The elements of an accessor as floats, normalized integers as their fraction. Empty if it reads
// outside its bufferView.
static std::vector<Vec> read(const tinygltf::Model &model, int index) {
    const tinygltf::Accessor &accessor = model.accessors[index];
    const tinygltf::BufferView &view = model.bufferViews.at(accessor.bufferView);
    const std::vector<unsigned char> &data = model.buffers.at(view.buffer).data;
    const size_t size = tinygltf::GetComponentSizeInBytes(accessor.componentType);
    const size_t components = tinygltf::GetTypeSizeInBytes(accessor.type);
    const size_t stride = view.byteStride ? view.byteStride : size * components;
    if (view.byteOffset + view.byteLength > data.size() ||
        accessor.byteOffset + stride * (accessor.count - 1) + size * components > view.byteLength) {
        return {};
    }
    std::vector<Vec> out(accessor.count, Vec{ 0, 0, 0, 0 });
    for (size_t i = 0; i < accessor.count; i++) {
        for (size_t c = 0; c < components && c < 4; c++) {
            const unsigned char *p = data.data() + view.byteOffset + accessor.byteOffset + i * stride + c * size;
            uint32_t u32; uint16_t u16; float f;
            memcpy(&u16, p, 2);
            switch (accessor.componentType) {
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:  f = accessor.normalized ? *p / 255.0f : *p; break;
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: f = accessor.normalized ? u16 / 65535.0f : u16; break;
                case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:   memcpy(&u32, p, 4); f = u32; break;
                default:                                     memcpy(&f, p, 4); break;
            }
            out[i][c] = f;
        }
    }
    return out;
}

static bool parse(const std::string &path, tinygltf::Model &model) {
    tinygltf::TinyGLTF loader;
    std::string error;
    const bool binary = path.substr(path.size() - 4) == ".glb";
    const bool ok = binary ? loader.LoadBinaryFromFile(&model, &error, path, {}, tinygltf::NO_REQUIRE)
                           : loader.LoadASCIIFromFile(&model, &error, path, path, {}, tinygltf::NO_REQUIRE);
    if (!ok || !error.empty()) {
        printf("  %s: %s\n", path.c_str(), error.c_str());
    }
    return ok && error.empty();
}

struct Loaded {
    int calls = 0;
    bool success = false;
    int vertices = 0, triangles = 0;
};

static void count(const std::shared_ptr<VRONode> &node, Loaded &loaded) {
    if (node->getGeometry()) {
        for (const auto &source : node->getGeometry()->getGeometrySources()) {
            loaded.vertices += source->getSemantic() == VROGeometrySourceSemantic::Vertex ? source->getVertexCount() : 0;
        }
        for (const auto &element : node->getGeometry()->getGeometryElements()) {
            loaded.triangles += element->getPrimitiveCount();
        }
    }
    for (const auto &child : node->getChildNodes()) {
        count(child, loaded);
    }
}

// The whole of the shipping loader.
static Loaded load(const std::string &path) {
    Loaded loaded;
    std::shared_ptr<VRONode> root = std::make_shared<VRONode>();
    VROGLTFLoader::loadGLTFFromResource(path, {}, VROResourceType::LocalFile, root, path.substr(path.size() - 4) == ".glb",
                                        VROTestCreateDriver(), [&loaded](std::shared_ptr<VRONode> node, bool success) {
        loaded.calls++;
        loaded.success = success;
    });
    count(root, loaded);
    return loaded;
}

#pragma mark - Sample models

typedef std::array<int, 3> Cell;

// The triangles of a primitive, found by where their centre is.
struct Triangles {
    std::vector<std::vector<Vec>> attributes;   // position first
    std::vector<std::array<int, 3>> corners;
    std::map<Cell, std::vector<int>> cells;
    float cellSize;

    Cell cell(const Vec &p) const {
        return { (int) floorf(p[0] / cellSize), (int) floorf(p[1] / cellSize), (int) floorf(p[2] / cellSize) };
    }
    Vec centre(int triangle) const {
        Vec sum = { 0, 0, 0, 0 };
        for (int corner : corners[triangle]) {
            for (int i = 0; i < 3; i++) sum[i] += attributes[0][corner][i] / 3;
        }
        return sum;
    }
};

static Triangles getTriangles(const tinygltf::Model &model, const tinygltf::Primitive &primitive,
                              const std::vector<std::string> &names, float cellSize) {
    Triangles out;
    out.cellSize = cellSize;
    for (const std::string &name : names) {
        out.attributes.push_back(read(model, primitive.attributes.at(name)));
    }
    const std::vector<Vec> indices = read(model, primitive.indices);
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        out.corners.push_back({ (int) indices[i][0], (int) indices[i + 1][0], (int) indices[i + 2][0] });
        out.cells[out.cell(out.centre((int) out.corners.size() - 1))].push_back((int) out.corners.size() - 1);
    }
    return out;
}

// How many triangles of a have no counterpart in b: the same corners in the same winding, with every
// attribute within its tolerance.
static int countUnmatched(const Triangles &a, const Triangles &b, const std::vector<float> &tolerances) {
    auto same = [&](int cornerA, int cornerB) {
        for (size_t i = 0; i < a.attributes.size(); i++) {
            for (int c = 0; c < 4; c++) {
                if (!(fabsf(a.attributes[i][cornerA][c] - b.attributes[i][cornerB][c]) <= tolerances[i])) return false;
            }
        }
        return true;
    };
    int unmatched = 0;
    for (int t = 0; t < (int) a.corners.size(); t++) {
        const Cell cell = a.cell(a.centre(t));
        bool found = false;
        for (int n = 0; n < 27 && !found; n++) {
            auto it = b.cells.find({ cell[0] + n % 3 - 1, cell[1] + n / 3 % 3 - 1, cell[2] + n / 9 - 1 });
            if (it == b.cells.end()) continue;
            for (int candidate : it->second) {
                for (int r = 0; r < 3 && !found; r++) {
                    found = same(a.corners[t][0], b.corners[candidate][r]) &&
                            same(a.corners[t][1], b.corners[candidate][(r + 1) % 3]) &&
                            same(a.corners[t][2], b.corners[candidate][(r + 2) % 3]);
                }
            }
        }
        unmatched += !found;
    }
    return unmatched;
}

// Counts, types, index range and bounds of every primitive the pass decoded.
static bool isConsistent(const tinygltf::Model &before, const tinygltf::Model &after) {
    for (size_t m = 0; m < after.meshes.size(); m++) {
        for (size_t p = 0; p < after.meshes[m].primitives.size(); p++) {
            const tinygltf::Primitive &original = before.meshes[m].primitives[p], &decoded = after.meshes[m].primitives[p];
            size_t vertices = 0;
            for (const auto &entry : decoded.attributes) {
                const tinygltf::Accessor &from = before.accessors[original.attributes.at(entry.first)];
                const tinygltf::Accessor &to = after.accessors[entry.second];
                const std::vector<Vec> values = read(after, entry.second);
                if (values.size() != from.count || to.componentType != from.componentType || to.type != from.type ||
                    to.normalized != from.normalized || (vertices != 0 && vertices != values.size())) {
                    return false;
                }
                vertices = values.size();
                // Quantization moves a position by a fraction of the mesh's largest side. The bounds these
                // files give for the rest are already a step wider than the values.
                float size = 0;
                for (size_t c = 0; c < from.minValues.size(); c++) {
                    size = std::max(size, (float) (from.maxValues[c] - from.minValues[c]));
                }
                const float slack = entry.first == "POSITION" ? size * 0.001f : (1 + size) * 0.01f;
                for (size_t c = 0; c < from.minValues.size() && c < 4; c++) {
                    float lowest = INFINITY, highest = -INFINITY;
                    for (const Vec &value : values) {
                        lowest = std::min(lowest, value[c]);
                        highest = std::max(highest, value[c]);
                    }
                    if (fabsf(lowest - from.minValues[c]) > slack || fabsf(highest - from.maxValues[c]) > slack) {
                        return false;
                    }
                }
            }
            const std::vector<Vec> indices = read(after, decoded.indices);
            if (indices.size() != before.accessors[original.indices].count) return false;
            for (const Vec &index : indices) {
                if (index[0] >= vertices) return false;
            }
        }
    }
    return true;
}

static void testSample(const std::string &models, const std::string &name) {
    const std::string dracoPath = models + "/" + name + "/glTF-Draco/" + name + ".gltf";
    const std::string plainPath = models + "/" + name + "/glTF-Binary/" + name + ".glb";
    tinygltf::Model draco, plain;
    std::string error;
    if (!parse(dracoPath, draco) || !parse(plainPath, plain)) {
        check(name + ": parses", false);
        return;
    }
    const tinygltf::Model before = draco;
    const bool decoded = decodeDracoMeshes(draco, error);
    check(name + ": decodes" + (decoded ? "" : ": " + error), decoded);
    if (!decoded) {
        return;
    }
    check(name + ": counts, types, index range and bounds match the accessors", isConsistent(before, draco));

    int triangles = 0, unmatched = 0;
    std::set<std::string> compared;
    for (size_t m = 0; m < draco.meshes.size(); m++) {
        for (size_t p = 0; p < draco.meshes[m].primitives.size(); p++) {
            const tinygltf::Primitive &a = draco.meshes[m].primitives[p], &b = plain.meshes[m].primitives[p];
            // How far apart quantization may put each attribute: fractions of the size of the
            // positions and of the texture, a few degrees, and nothing for the joints.
            std::vector<std::string> names = { "POSITION" };
            const tinygltf::Accessor &position = plain.accessors[b.attributes.at("POSITION")];
            float size = 0;
            for (int c = 0; c < 3; c++) size = std::max(size, (float) (position.maxValues[c] - position.minValues[c]));
            std::vector<float> tolerances = { size / 1000 };
            for (const auto &entry : a.attributes) {
                if (entry.first == "POSITION" || !b.attributes.count(entry.first)) continue;
                names.push_back(entry.first);
                tolerances.push_back(entry.first == "JOINTS_0" ? 0 : entry.first == "NORMAL" || entry.first == "TANGENT" ? 0.05f : 0.01f);
            }
            compared.insert(names.begin(), names.end());
            const Triangles decoded = getTriangles(draco, a, names, size / 200), original = getTriangles(plain, b, names, size / 200);
            triangles += decoded.corners.size() + original.corners.size();
            unmatched += countUnmatched(decoded, original, tolerances) + countUnmatched(original, decoded, tolerances);
        }
    }
    std::string list;
    for (const std::string &attribute : compared) list += " " + attribute;
    check(name + ": " + std::to_string(unmatched) + " of " + std::to_string(triangles) +
          " triangles differ from the uncompressed model:" + list, unmatched == 0);

    const Loaded a = load(dracoPath), b = load(plainPath);
    check(name + ": loads, with the triangles of the uncompressed model",
          a.calls == 1 && a.success && a.vertices > 0 && a.triangles == b.triangles);
}

#pragma mark - Small meshes

// A Draco stream with nothing compressed: the sequential method, raw indices, raw values.
struct Attribute {
    int type, dataType, components, normalized, id;
    std::string values;
};

static std::string varint(uint32_t value) {
    std::string out;
    for (; value >= 128; value >>= 7) out += (char) (value & 127 | 128);
    return out + (char) value;
}

template <typename T>
static std::string bytes(const std::vector<T> &values) {
    return std::string((const char *) values.data(), values.size() * sizeof(T));
}

static std::string dracoMesh(int points, const std::vector<int> &indices, const std::vector<Attribute> &attributes) {
    std::string out = std::string("DRACO\2\2\1\0\0\0", 11) + varint((uint32_t) indices.size() / 3) + varint(points) + '\1';
    for (int index : indices) {
        out += (char) index;
        if (points >= 256) out += (char) (index >> 8);
    }
    out += '\1' + varint((uint32_t) attributes.size());
    for (const Attribute &a : attributes) {
        for (int value : { a.type, a.dataType, a.components, a.normalized }) out += (char) value;
        out += varint(a.id);
    }
    out += std::string(attributes.size(), '\0');
    for (const Attribute &a : attributes) out += a.values;
    return out;
}

enum { DRACO_UINT8 = 2, DRACO_UINT16 = 4, DRACO_UINT32 = 6, DRACO_FLOAT32 = 9 };

static std::string quad(float x) {
    return dracoMesh(4, { 0, 1, 2, 2, 1, 3 }, {
        { 0, DRACO_FLOAT32, 3, 0, 7, bytes<float>({ x, 0, 0,  x + 1, 0, 0,  x, 1, 0,  x + 1, 1, 0 }) },
        { 2, DRACO_FLOAT32, 3, 0, 3, bytes<float>({ 0, 0.5f, 1,  1, 0, 0,  0, 1, 0,  0, 0, 1 }) },
        { 4, DRACO_UINT8, 4, 0, 300, bytes<uint8_t>({ 1, 2, 3, 255,  0, 0, 0, 0,  4, 5, 6, 7,  8, 9, 10, 11 }) },
    });
}

// Two quads, each compressed on its own, whose primitives share their accessors.
static const std::string kQuads = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
"extensionsUsed":["KHR_draco_mesh_compression"],"extensionsRequired":["KHR_draco_mesh_compression"],
"buffers":[{"byteLength":TOTAL}],
"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":SIZE},{"buffer":0,"byteOffset":SIZE,"byteLength":SIZE}],
"accessors":[{"componentType":5123,"count":6,"type":"SCALAR"},{"componentType":5126,"count":4,"type":"VEC3"},
{"componentType":5121,"normalized":true,"count":4,"type":"VEC3"},{"componentType":5123,"count":4,"type":"VEC4"}],
"meshes":[{"primitives":[
{"attributes":{"POSITION":1,"COLOR_0":2,"JOINTS_0":3},"indices":0,"extensions":{"KHR_draco_mesh_compression":{"bufferView":0,"attributes":{"POSITION":7,"COLOR_0":3,"JOINTS_0":300}}}},
{"attributes":{"POSITION":1},"indices":0,"extensions":{"KHR_draco_mesh_compression":{"bufferView":1,"attributes":{"POSITION":7}}}},
{"attributes":{"POSITION":1},"indices":0,"extensions":{"KHR_draco_mesh_compression":{"bufferView":1,"attributes":{"POSITION":7}}}}]}]})";

static std::string replaced(std::string text, const std::string &from, const std::string &to, bool all = false) {
    size_t at = text.find(from);
    if (at == std::string::npos) {
        check("test bug: '" + from + "' is not in the file", false);
    }
    for (; at != std::string::npos; at = all ? text.find(from, at + to.size()) : std::string::npos) {
        text.replace(at, from.size(), to);
    }
    return text;
}

static std::string glb(std::string json, std::string bin) {
    json.resize((json.size() + 3) / 4 * 4, ' ');
    bin.resize((bin.size() + 3) / 4 * 4, '\0');
    const uint32_t header[] = { 0x46546C67, 2, (uint32_t) (28 + json.size() + bin.size()), (uint32_t) json.size(), 0x4E4F534A };
    const uint32_t chunk[] = { (uint32_t) bin.size(), 0x004E4942 };
    return std::string((const char *) header, 20) + json + std::string((const char *) chunk, 8) + bin;
}

static std::string sTemp;
static std::string writeTemp(const std::string &contents) {
    const std::string path = sTemp + "/test.glb";
    FILE *file = fopen(path.c_str(), "wb");
    fwrite(contents.data(), 1, contents.size(), file);
    fclose(file);
    return path;
}

// Fills in the sizes for two compressed meshes of one size, then parses the file.
static std::string quadsFile(const std::string &json, const std::string &first, const std::string &second) {
    return writeTemp(glb(replaced(replaced(json, "TOTAL", std::to_string(first.size() * 2)), "SIZE", std::to_string(first.size()), true),
                         first + second));
}

static bool decodeFile(const std::string &path, tinygltf::Model &model, std::string &error) {
    return parse(path, model) && decodeDracoMeshes(model, error);
}

static void testSmallMeshes() {
    tinygltf::Model model;
    std::string error;
    std::string path = quadsFile(kQuads, quad(0), quad(10));
    const bool decoded = decodeFile(path, model, error);
    check("quads: decode" + (decoded ? "" : ": " + error), decoded);
    if (!decoded) {
        return;
    }
    const std::vector<tinygltf::Primitive> &primitives = model.meshes[0].primitives;
    check("quads: primitives that share accessors keep their own data",
          read(model, primitives[0].attributes.at("POSITION"))[1] == Vec{ 1, 0, 0, 0 } &&
          read(model, primitives[1].attributes.at("POSITION"))[1] == Vec{ 11, 0, 0, 0 });
    check("quads: primitives that share compressed data share the result",
          primitives[1].attributes == primitives[2].attributes && primitives[1].indices == primitives[2].indices);
    check("quads: the original accessors are untouched", model.accessors[0].bufferView == -1 && model.accessors[1].bufferView == -1);

    const tinygltf::Accessor &color = model.accessors[primitives[0].attributes.at("COLOR_0")];
    const unsigned char *colors = model.buffers[model.bufferViews[color.bufferView].buffer].data.data();
    check("quads: a float colour is written as the normalized bytes of its accessor, padded to 4",
          model.bufferViews[color.bufferView].byteStride == 4 && colors[0] == 0 && colors[1] == 128 && colors[2] == 255 && colors[4] == 255);
    check("quads: byte joints are written as the shorts of their accessor",
          read(model, primitives[0].attributes.at("JOINTS_0"))[0] == Vec{ 1, 2, 3, 255 });
    const Loaded loaded = load(path);
    check("quads: load", loaded.success && loaded.vertices == 12 && loaded.triangles == 6);

    model = {};
    path = quadsFile(replaced(replaced(kQuads, R"({"componentType":5123,"count":6)", R"({"componentType":5123,"count":4)"),
                              R"("indices":0,)", R"("indices":0,"mode":5,)", true), quad(0), quad(10));
    check("strip: is decoded to a list of its triangles", decodeFile(path, model, error) &&
          model.meshes[0].primitives[0].mode == TINYGLTF_MODE_TRIANGLES &&
          model.accessors[model.meshes[0].primitives[0].indices].count == 6);

    // 300 vertices: their indices are shorts in the stream, and only fit an accessor of shorts or wider.
    std::vector<int> indices;
    std::vector<float> positions;
    for (int i = 0; i < 300; i++) {
        indices.push_back(299 - i);
        for (int c = 0; c < 3; c++) positions.push_back(i * 3 + c);
    }
    const std::string large = dracoMesh(300, indices, { { 0, DRACO_FLOAT32, 3, 0, 7, bytes(positions) } });
    std::string json = replaced(kQuads, R"("COLOR_0":2,"JOINTS_0":3)", R"("COLOR_1":2)");
    json = replaced(replaced(replaced(json, R"("POSITION":1,"COLOR_1":2)", R"("POSITION":1)"), R"("COLOR_0":3,"JOINTS_0":300)", R"("COLOR_0":3)"),
                    R"("count":4,"type":"VEC3"},)", R"("count":300,"type":"VEC3"},)");
    json = replaced(json, R"("count":6)", R"("count":300)");
    for (int type : { 5121, 5123, 5125 }) {
        model = {};
        error.clear();
        path = quadsFile(replaced(json, R"({"componentType":5123,)", "{\"componentType\":" + std::to_string(type) + ","), large, large);
        const bool decoded = decodeFile(path, model, error);
        check("300 vertices, indices of type " + std::to_string(type) + ": " + (type == 5121 ? "refused" : "decode"),
              type == 5121 ? !decoded && error.find("does not fit") != std::string::npos
                           : decoded && read(model, model.meshes[0].primitives[0].indices)[0][0] == 299);
    }
}

// A quad compressed and uncompressed, with an attribute the compressed data does not have.
static void testFallback() {
    const std::string compressed = quad(0) + std::string((4 - quad(0).size() % 4) % 4, '\0');
    const std::string plain = bytes<uint16_t>({ 0, 1, 2, 2, 1, 3, 0, 0 }) + bytes<float>({ 5, 0, 0,  6, 0, 0,  5, 1, 0,  6, 1, 0 }) +
                              bytes<float>({ 0, 0,  1, 0,  0, 1,  0.25f, 0.75f });
    const std::string offset = std::to_string(compressed.size());
    const std::string json = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
"extensionsUsed":["KHR_draco_mesh_compression"],"buffers":[{"byteLength":)" + std::to_string(compressed.size() + plain.size()) + R"(}],
"bufferViews":[{"buffer":0,"byteLength":)" + std::to_string(quad(0).size()) + R"(},{"buffer":0,"byteOffset":)" + offset + R"(,"byteLength":96}],
"accessors":[{"bufferView":1,"componentType":5123,"count":6,"type":"SCALAR"},{"bufferView":1,"byteOffset":16,"componentType":5126,"count":4,"type":"VEC3"},
{"bufferView":1,"byteOffset":64,"componentType":5126,"count":4,"type":"VEC2"}],
"meshes":[{"primitives":[{"attributes":{"POSITION":1,"TEXCOORD_0":2},"indices":0,
"extensions":{"KHR_draco_mesh_compression":{"bufferView":0,"attributes":{"POSITION":7}}}}]}]})";

    tinygltf::Model model;
    std::string error;
    std::string path = writeTemp(glb(json, compressed + plain));
    check("fallback: uncompressed data is used when the file has it", decodeFile(path, model, error) &&
          model.buffers.size() == 1 && model.accessors.size() == 3 && model.meshes[0].primitives[0].attributes.at("POSITION") == 1);
    const Loaded loaded = load(path);
    check("fallback: loads", loaded.success && loaded.vertices == 4 && loaded.triangles == 2);

    model = {};
    path = writeTemp(glb(replaced(json, R"("indices":0,)", ""), compressed + plain));
    check("fallback: is used without indices too", decodeFile(path, model, error) && model.accessors.size() == 3 && load(path).success);

    model = {};
    path = writeTemp(glb(replaced(json, R"("buffers")", R"("extensionsRequired":["KHR_draco_mesh_compression"],"buffers")"), compressed + plain));
    check("fallback: is ignored when the file requires the extension", decodeFile(path, model, error) &&
          read(model, model.meshes[0].primitives[0].attributes.at("POSITION"))[1] == Vec{ 1, 0, 0, 0 });
    check("fallback: an attribute the extension does not list is left alone",
          model.meshes[0].primitives[0].attributes.at("TEXCOORD_0") == 2 && read(model, 2)[3] == Vec{ 0.25f, 0.75f, 0, 0 });
}

#pragma mark - Broken files

static std::atomic<int64_t> sHeap(0), sPeak(0);

static void countHeap() {
    __sanitizer_install_malloc_and_free_hooks([](const volatile void *, size_t size) {
        const int64_t heap = sHeap += size;
        for (int64_t peak = sPeak; heap > peak && !sPeak.compare_exchange_weak(peak, heap);) {}
    }, [](const volatile void *block) { sHeap -= __sanitizer_get_allocated_size(block); });
}

// The mesh metadata of a stream: each level claims as much metadata below it as there are bytes left.
static std::string nestedMetadata(size_t size) {
    std::string out = std::string("DRACO\2\2\1\1\0\x80\0\0", 13);
    out += varint((uint32_t) (size - out.size() - 3));
    for (int level = 0; level < 1000; level++) {
        out += std::string(2, '\0');
        out += varint((uint32_t) (size - out.size() - 3));
    }
    out.resize(size, '\0');
    return out;
}

// One attribute whose symbol table claims 64 symbols for each byte.
static std::string symbolTable(uint32_t size) {
    return std::string("DRACO\2\2\1\0\0\0\2\4\1\0\1\2\2\1\3\1\1\0\2\3\0\7\1\xfe\1\1\x12", 32) + varint(size * 64 + 1) +
           std::string(size, '\xff') + std::string("\2\0\x40\1\0", 5);
}

static void testBroken(const std::string &models) {
    struct Case { const char *name, *from, *to, *error; };
    const Case cases[] = {
        { "wrong attribute id", R"("POSITION":7)", R"("POSITION":8)", "no attribute with the id" },
        { "attribute id that is not a number", R"("POSITION":7)", R"("POSITION":"7")", "no valid accessor or id" },
        { "accessor out of range", R"("POSITION":1)", R"("POSITION":99)", "no valid accessor or id" },
        { "bufferView out of range", R"("bufferView":0)", R"("bufferView":2)", "out of range" },
        { "negative bufferView", R"("bufferView":0)", R"("bufferView":-7)", "out of range" },
        { "no bufferView", R"("bufferView":0,)", "", "out of range" },
        { "no attributes", R"("attributes":{"POSITION":7}}}})", R"("mode":4}}})", "no attributes" },
        { "bufferView past its buffer", R"("byteOffset":0)", R"("byteOffset":1000000)", "outside its buffer" },
        { "bufferView longer than its buffer", R"("byteLength":SIZE)", R"("byteLength":4294967295)", "outside its buffer" },
        { "buffer out of range", R"({"buffer":0)", R"({"buffer":4)", "buffer is out of range" },
        { "wrong vertex count", R"("count":4,"type":"VEC3")", R"("count":5,"type":"VEC3")", "POSITION has another number of vertices" },
        { "accessors that disagree on the vertex count", R"("count":4,"type":"VEC4")", R"("count":3,"type":"VEC4")", "vertices" },
        { "wrong index count", R"("count":6)", R"("count":9)", "2 triangles, the index accessor 3" },
        { "index count that is no list of triangles", R"("count":6)", R"("count":7)", "index accessor" },
        { "no indices", R"("indices":0,)", "", "index accessor" },
        { "indices out of range", R"("indices":0,)", R"("indices":44,)", "index accessor" },
        { "wrong number of components", R"("count":4,"type":"VEC3")", R"("count":4,"type":"VEC2")", "type does not match" },
        { "unknown component type", R"({"componentType":5126)", R"({"componentType":5000)", "" },
        { "float indices", R"({"componentType":5123)", R"({"componentType":5126)", "component type" },
        { "points", R"("indices":0,)", R"("indices":0,"mode":0,)", "only triangles" },
    };
    for (const Case &c : cases) {
        tinygltf::Model model;
        std::string error;
        const std::string path = quadsFile(replaced(kQuads, c.from, c.to), quad(0), quad(10));
        const bool refused = !decodeFile(path, model, error);
        const Loaded loaded = load(path);
        check(std::string("broken: ") + c.name + ": " + error,
              refused && error.find(c.error) != std::string::npos && loaded.calls == 1 && !loaded.success);
    }

    {
        tinygltf::Model model;
        std::string error;
        std::string json = replaced(replaced(kQuads, R"(,"JOINTS_0":300)", ""), R"("count":4,"type":"VEC4")", R"("count":3,"type":"VEC4")");
        const bool refused = !decodeFile(quadsFile(json, quad(0), quad(10)), model, error);
        check("broken: an attribute that is not compressed, with fewer vertices: " + error,
              refused && error.find("uncompressed attribute") != std::string::npos);
        json = replaced(kQuads, R"("indices":0,)", R"("indices":0,"targets":[{"POSITION":0}],)");
        error.clear();
        check("broken: a morph target with more vertices", !decodeFile(quadsFile(json, quad(0), quad(10)), model, error) &&
              error.find("uncompressed attribute") != std::string::npos);
    }

    const std::string whole = quad(0);
    auto refuses = [&](const std::string &name, const std::string &data, const std::string &expected) {
        tinygltf::Model model;
        std::string error;
        const bool refused = !decodeFile(quadsFile(kQuads, data, data), model, error);
        check("broken: " + name + ": " + error, refused && error.find(expected) != std::string::npos);
    };
    int accepted = 0;
    for (size_t size = 1; size < whole.size(); size++) {
        tinygltf::Model model;
        std::string error;
        accepted += decodeFile(quadsFile(kQuads, whole.substr(0, size), whole.substr(0, size)), model, error);
    }
    check("broken: data cut short at each of its " + std::to_string(whole.size()) + " bytes", accepted == 0);
    refuses("not Draco data", "DRACA" + whole.substr(5), "Not a Draco file");
    refuses("a later bitstream version", replaced(whole, "DRACO\2\2", "DRACO\2\3"), "version");
    refuses("a point cloud", whole.substr(0, 7) + '\0' + whole.substr(8), "incompatible");
    refuses("unknown encoding method", whole.substr(0, 8) + '\7' + whole.substr(9), "unknown encoding method 7");
    refuses("data with another number of vertices", dracoMesh(3, { 0, 1, 2, 2, 1, 0 }, { { 0, DRACO_FLOAT32, 3, 0, 7, std::string(36, '\0') } }),
            "the data has 3 vertices, the accessors 4");
    refuses("more attributes than any mesh has", dracoMesh(4, { 0, 1, 2, 2, 1, 3 }, std::vector<Attribute>(65, { 4, DRACO_UINT8, 1, 0, 7, "1234" })),
            "65 attributes");
    for (const auto &entry : std::map<std::string, std::string>{ { "metadata", nestedMetadata(1 << 16) }, { "symbols", symbolTable(1 << 20) } }) {
        const int64_t before = sHeap;
        sPeak = before;
        refuses(entry.first + " that the data has no room for", entry.second, "");
        check("broken: ... within " + std::to_string((sPeak - before) >> 20) + " MB", sPeak - before < 32 << 20);
    }
    std::string farIndex = whole;
    farIndex[14] = 9;
    refuses("an index past the vertices", farIndex, "geometry");

    // Millions of triangles in 30 bytes: refused before anything is allocated for them.
    for (uint32_t faces : { 1u << 30, 2000000u }) {
        const std::string huge = std::string("DRACO\2\2\1\1\0\0\0", 12) + varint(faces / 2) + varint(faces) + '\4' + varint(faces) + varint(0);
        tinygltf::Model model;
        std::string error;
        const std::string json = replaced(kQuads, R"("count":6)", R"("count":)" + std::to_string(3ull * faces));
        const bool refused = !decodeFile(quadsFile(json, huge, huge), model, error);
        check("broken: " + std::to_string(faces) + " triangles claimed: " + error, refused && error.find("too large") != std::string::npos);
    }

    // One mesh of 30 MB, named again and again: each decodes within the limit, together they do not.
    const int points = 60000;
    const Attribute wide = { 4, DRACO_UINT8, 255, 0, 1, std::string(points * 255, '\0') };
    const std::string large = dracoMesh(points, { 0, 1, 2 }, { { 0, DRACO_FLOAT32, 3, 0, 7, std::string(points * 12, '\0') }, wide, wide });
    for (int uses : { 4, 40 }) {
        std::string views, primitives;
        for (int i = 0; i < uses; i++) {
            const std::string comma = i ? "," : "";
            views += comma + R"({"buffer":0,"byteLength":)" + std::to_string(large.size()) + "}";
            primitives += comma + R"({"attributes":{"POSITION":1},"indices":0,"extensions":{"KHR_draco_mesh_compression":{"bufferView":)" +
                std::to_string(i) + R"(,"attributes":{"POSITION":7}}}})";
        }
        const std::string json = R"({"asset":{"version":"2.0"},"extensionsUsed":["KHR_draco_mesh_compression"],"extensionsRequired":["KHR_draco_mesh_compression"],
"buffers":[{"byteLength":)" + std::to_string(large.size()) + R"(}],"bufferViews":[)" + views + R"(],
"accessors":[{"componentType":5123,"count":3,"type":"SCALAR"},{"componentType":5126,"count":60000,"type":"VEC3"}],"meshes":[{"primitives":[)" + primitives + "]}]}";
        tinygltf::Model model;
        std::string error;
        const bool decoded = decodeFile(writeTemp(glb(json, large)), model, error);
        check("broken: a large mesh used " + std::to_string(uses) + " times: " + error,
              uses == 4 ? decoded : !decoded && error.find("too large") != std::string::npos);
    }

    // Whatever random damage makes of the data, it may only be refused or decode to something in range.
    std::mt19937 random(1);
    for (const char *name : { "Box", "RiggedFigure", "MorphPrimitivesTest" }) {
        tinygltf::Model original;
        parse(models + "/" + name + "/glTF-Draco/" + name + ".gltf", original);
        int decoded = 0, runs = 4000;
        bool inRange = true;
        for (int run = 0; run < runs; run++) {
            tinygltf::Model damaged = original;
            for (const tinygltf::Mesh &mesh : original.meshes) {
                for (const tinygltf::Primitive &primitive : mesh.primitives) {
                    const tinygltf::BufferView &view = damaged.bufferViews[primitive.extensions.at("KHR_draco_mesh_compression").Get("bufferView").Get<int>()];
                    // Half of the time in the first bytes, where the counts and the methods are.
                    const size_t range = random() % 2 ? view.byteLength : std::min<size_t>(view.byteLength, 64);
                    for (int n = random() % 3; n >= 0; n--) {
                        damaged.buffers[view.buffer].data[view.byteOffset + random() % range] = (unsigned char) random();
                    }
                }
            }
            std::string ignored;
            if (!decodeDracoMeshes(damaged, ignored)) continue;
            decoded++;
            for (const tinygltf::Mesh &mesh : damaged.meshes) {
                for (const tinygltf::Primitive &primitive : mesh.primitives) {
                    const size_t vertices = damaged.accessors[primitive.attributes.at("POSITION")].count;
                    for (const Vec &index : read(damaged, primitive.indices)) inRange = inRange && index[0] < vertices;
                }
            }
        }
        check(std::string("broken: ") + name + " damaged at random, " + std::to_string(runs) + " times (" + std::to_string(decoded) + " still decode)", inRange);
    }
}

// What the parser used to refuse, or never checked, in files without Draco.
static void testUncompressed() {
    const std::string bin = bytes<uint16_t>({ 0, 1, 2, 0 }) + bytes<float>({ 0, 0, 0,  1, 0, 0,  0, 1, 0 });
    const std::string json = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
"buffers":[{"byteLength":44}],"bufferViews":[{"buffer":0,"byteLength":8},{"buffer":0,"byteOffset":8,"byteLength":36}],
"accessors":[{"bufferView":0,"componentType":5123,"count":3,"type":"SCALAR"},{"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"}],
"meshes":[{"primitives":[{"attributes":{"POSITION":1},"indices":0}]}]})";
    // The triangles or lines that it loads with, 0 if it must be refused.
    struct Case { const char *name, *from, *to; int primitives; };
    const Case cases[] = {
        { "a triangle", "", "", 1 },
        { "an attribute without data", R"("bufferView":1,"componentType":5126,)", R"("componentType":5126,)", 0 },
        { "indices without a bufferView", R"("bufferView":0,)", "", 0 },
        { "indices past their bufferView", R"("componentType":5123,"count":3)", R"("componentType":5123,"count":6)", 0 },
        { "indices with an offset past their bufferView", R"("bufferView":0,)", R"("bufferView":0,"byteOffset":4000000000,)", 0 },
        { "positions past their bufferView", R"("bufferView":1,"componentType":5126,"count":3)", R"("bufferView":1,"componentType":5126,"count":4)", 0 },
        { "positions in a bufferView that does not exist", R"("bufferView":1,)", R"("bufferView":6,)", 0 },
        { "positions in a buffer that does not exist", R"({"buffer":0,"byteOffset":8)", R"({"buffer":3,"byteOffset":8)", 0 },
        { "a bufferView past its buffer", R"("byteOffset":8)", R"("byteOffset":80)", 0 },
        { "a byteStride smaller than a position", R"("byteOffset":8)", R"("byteStride":4,"byteOffset":8)", 0 },
        { "indices in an accessor that does not exist", R"("indices":0)", R"("indices":99)", 0 },
        { "positions in an accessor that does not exist", R"("POSITION":1)", R"("POSITION":99)", 0 },
        { "bind matrices in an accessor that does not exist", R"("meshes")", R"("skins":[{"joints":[0],"inverseBindMatrices":99}],"meshes")", 0 },
        { "bind matrices that are positions", R"("meshes")", R"("skins":[{"joints":[0],"inverseBindMatrices":1}],"meshes")", 0 },
        { "animation times in an accessor that does not exist", R"("meshes")", R"("animations":[{"channels":[{"sampler":0,"target":{"node":0,"path":"translation"}}],"samplers":[{"input":99,"output":1}]}],"meshes")", 0 },
        { "signed byte indices", R"("componentType":5123)", R"("componentType":5120)", 0 },
        { "indices that are vectors", R"("count":3,"type":"SCALAR")", R"("count":1,"type":"VEC3")", 0 },
        { "an image past its buffer", R"("bufferViews":[)", R"("images":[{"bufferView":0,"mimeType":"image/png"}],"bufferViews":[{"buffer":0,"byteLength":3600},)", 0 },
        { "an image in a buffer that does not exist", R"("bufferViews":[)", R"("images":[{"bufferView":0,"mimeType":"image/png"}],"bufferViews":[{"buffer":3,"byteLength":4},)", 0 },
        { "a line loop", R"("indices":0)", R"("indices":0,"mode":2)", 2 },
        { "no indices", R"(},"indices":0)", "}", 1 },
        { "sparse values past their buffer", R"("bufferView":1,"componentType":5126,)",
          R"("bufferView":1,"sparse":{"count":2,"indices":{"bufferView":0,"componentType":5123},"values":{"bufferView":1,"byteOffset":24}},"componentType":5126,)", 0 },
        { "sparse values within their buffer", R"("bufferView":1,"componentType":5126,)",
          R"("bufferView":1,"sparse":{"count":2,"indices":{"bufferView":0,"componentType":5123},"values":{"bufferView":1,"byteOffset":12}},"componentType":5126,)", 1 },
    };
    for (const Case &c : cases) {
        std::string text = *c.from ? replaced(json, c.from, c.to) : json;
        const Loaded loaded = load(writeTemp(glb(text, bin)));
        check(std::string("uncompressed: ") + c.name + (c.primitives ? "" : ": refused"),
              loaded.calls == 1 && loaded.success == (c.primitives > 0) &&
              (!c.primitives || (loaded.vertices == 3 && loaded.triangles == c.primitives)));
    }
    for (const char *type : { "MAT4", "SCALAR" }) {
        std::string skin = replaced(json, R"("byteLength":44)", R"("byteLength":108)");
        skin = replaced(skin, R"("byteLength":36}])", R"("byteLength":36},{"buffer":0,"byteOffset":44,"byteLength":64}])");
        skin = replaced(skin, R"("type":"VEC3"}])", R"("type":"VEC3"},{"bufferView":2,"componentType":5126,"count":1,"type":")" + std::string(type) + R"("}])");
        skin = replaced(skin, R"("meshes")", R"("skins":[{"joints":[0],"inverseBindMatrices":2}],"meshes")");
        const bool matrix = std::string(type) == "MAT4";
        check(std::string("uncompressed: bind matrices of type ") + type + (matrix ? "" : ": refused"),
              load(writeTemp(glb(skin, bin + std::string(64, '\0')))).success == matrix);
    }
    const std::string sparse = replaced(replaced(json, R"(},"indices":0)", "}"), R"("bufferView":1,"componentType":5126,"count":3)",
        R"("sparse":{"count":1,"indices":{"bufferView":0,"componentType":5123},"values":{"bufferView":1}},"componentType":5126,"count":1000000000000)");
    check("uncompressed: 10^12 sparse positions without a bufferView: refused", !load(writeTemp(glb(sparse, bin))).success);
    std::string loop = replaced(replaced(json, R"("indices":0)", R"("indices":0,"mode":2)"), R"("componentType":5123,"count":3)", R"("componentType":5123,"count":2)");
    loop = replaced(loop, R"({"buffer":0,"byteLength":8})", R"({"buffer":0,"byteStride":4,"byteLength":8})");
    check("uncompressed: a line loop with a byteStride", load(writeTemp(glb(loop, bin))).calls == 1);
    loop = replaced(loop, R"("componentType":5123,"count":2)", R"("componentType":5123,"count":0)");
    check("uncompressed: a line loop of nothing: refused", !load(writeTemp(glb(loop, bin))).success);
}

static void testUnchanged(const std::string &path) {
    tinygltf::Model model;
    std::string error;
    parse(path, model);
    const tinygltf::Model before = model;
    bool same = decodeDracoMeshes(model, error) && model.accessors.size() == before.accessors.size() &&
                model.bufferViews.size() == before.bufferViews.size() && model.buffers.size() == before.buffers.size();
    for (size_t i = 0; same && i < model.buffers.size(); i++) same = model.buffers[i].data == before.buffers[i].data;
    for (size_t m = 0; same && m < model.meshes.size(); m++) {
        for (size_t p = 0; same && p < model.meshes[m].primitives.size(); p++) {
            const tinygltf::Primitive &a = model.meshes[m].primitives[p], &b = before.meshes[m].primitives[p];
            same = a.attributes == b.attributes && a.indices == b.indices && a.mode == b.mode;
        }
    }
    check("without Draco: " + path.substr(path.rfind('/') + 1) + " is left as it is, and loads", same && load(path).success);
}

int main(int argc, char **argv) {
    // Usage: the folder with the Khronos models, a folder for temporary files, any other .glb files to load.
    if (argc < 3) return 1;
    const std::string models = argv[1];
    sTemp = argv[2];
    VROThreadRestricted::setThread(VROThreadName::Renderer);
    countHeap();
    // The loader looks for the files a .gltf names from the working directory.
    chdir("/");

    printf("KHR_draco_mesh_compression\n\n");
    for (const char *name : { "Box", "Duck", "Avocado", "CesiumMan", "RiggedFigure", "BrainStem", "MorphPrimitivesTest", "CesiumMilkTruck", "VirtualCity" }) {
        testSample(models, name);
    }
    testSmallMeshes();
    testFallback();
    testBroken(models);
    testUncompressed();
    testUnchanged(models + "/CesiumMan/glTF-Binary/CesiumMan.glb");
    testUnchanged(models + "/MorphPrimitivesTest/glTF-Binary/MorphPrimitivesTest.glb");
    testUnchanged(models + "/SimpleSparseAccessor/glTF/SimpleSparseAccessor.gltf");
    for (int i = 3; i < argc; i++) {
        const Loaded loaded = load(argv[i]);
        check(std::string(argv[i]).substr(std::string(argv[i]).rfind('/') + 1) + ": loads, " + std::to_string(loaded.vertices) + " vertices, " +
              std::to_string(loaded.triangles) + " triangles", loaded.success && loaded.triangles > 0);
    }

    printf("\n%s  (%d failures)\n", sFails == 0 ? "ALL GREEN" : "FAILURES", sFails);
    return sFails == 0 ? 0 : 1;
}
