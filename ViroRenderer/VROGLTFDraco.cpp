//
//  VROGLTFDraco.cpp
//  ViroRenderer
//
//  Copyright © 2026 ReactVision. All rights reserved.
//

// Before any include: assert.h, included under the hidden visibility below, would declare the C
// library's assert handler as hidden, and a debug build would not link.
#ifndef NDEBUG
#define NDEBUG
#endif

// scripts/build-draco.sh builds libdraco.a with its namespace renamed the same way.
#define draco viro_draco

#include "VROGLTFDraco.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <utility>
#include <vector>
#include "tiny_gltf.h"

#pragma GCC visibility push(hidden)
#include "draco/compression/mesh/mesh_edgebreaker_decoder.h"
#include "draco/compression/mesh/mesh_sequential_decoder.h"
#include "draco/core/varint_decoding.h"

namespace {

const char *const kDracoExtension = "KHR_draco_mesh_compression";

// A few bytes of compressed data can claim any number of triangles, so this caps what is allocated to
// decode one mesh, with the meshes decoded before it. A mesh with five attributes reaches it at about
// 1.4 million triangles.
const uint64_t kMaxBytes = 1024 * 1024 * 1024;

// The same, added up over a file, as a file can name one compressed mesh any number of times.
const uint64_t kMaxFileBytes = 4 * kMaxBytes;

// The most Draco keeps per triangle for the connectivity, and again for each attribute with its own seams.
const uint64_t kConnectivityBytesPerFace = 128;

// Every attribute costs time, used or not, however few vertices there are.
const int kMaxAttributes = 64;

bool readEdgebreakerCounts(draco::DecoderBuffer buffer, uint32_t *outFaces, uint32_t *outTables) {
    uint32_t vertices;
    uint8_t attributes;
    if (!draco::DecodeVarint(&vertices, &buffer) || !draco::DecodeVarint(outFaces, &buffer) ||
        !buffer.Decode(&attributes)) {
        return false;
    }
    *outTables = 1 + attributes;
    return true;
}

bool readSequentialCounts(draco::DecoderBuffer buffer, uint32_t *outFaces, uint32_t *outTables) {
    *outTables = 1;
    return draco::DecodeVarint(outFaces, &buffer);
}

/*
 One of Draco's mesh decoders, made to check the sizes in the compressed data before it allocates for
 them. readCounts gets a copy of the buffer, so the decoder still reads the counts itself.
 */
template <typename Decoder, bool (*readCounts)(draco::DecoderBuffer, uint32_t *, uint32_t *)>
class CheckedDecoder : public Decoder {
public:
    // Zero faces accepts any number of them.
    CheckedDecoder(size_t faces, size_t points, uint64_t decodedBytes, uint64_t &fileBytes) :
        _faces(faces), _points(points), _bytes(decodedBytes), _fileBytes(fileBytes) {}

    bool decode(draco::DecoderBuffer &buffer, draco::Mesh &outMesh, std::string &outError) {
        draco::DecoderOptions options;
        const draco::Status status = this->Decode(options, &buffer, &outMesh);
        if (!status.ok()) {
            outError = _reason.empty() ? status.error_msg_string() : _reason;
        }
        return status.ok();
    }

protected:
    bool DecodeConnectivity() override {
        uint32_t faces = 0, tables = 0;
        if (!readCounts(*this->buffer(), &faces, &tables)) {
            return false;
        }
        if (_faces != 0 && faces != _faces) {
            _reason = "the data has " + std::to_string(faces) + " triangles, the index accessor " + std::to_string(_faces);
            return false;
        }
        return reserve(faces * kConnectivityBytesPerFace * tables) && Decoder::DecodeConnectivity();
    }

    // Called once the attributes are known and before any of their values are read.
    bool DecodeAllAttributes() override {
        const draco::PointCloud &mesh = *this->point_cloud();
        if (mesh.num_points() != _points) {
            _reason = "the data has " + std::to_string(mesh.num_points()) + " vertices, the accessors " + std::to_string(_points);
            return false;
        }
        if (mesh.num_attributes() > kMaxAttributes) {
            _reason = "the data has " + std::to_string(mesh.num_attributes()) + " attributes";
            return false;
        }
        uint64_t bytesPerPoint = 0;
        for (int i = 0; i < mesh.num_attributes(); i++) {
            // The value, the integers it is decoded from, and its place in the attribute.
            const draco::PointAttribute &attribute = *mesh.attribute(i);
            bytesPerPoint += attribute.num_components() * (draco::DataTypeLength(attribute.data_type()) + 4) + 4;
        }
        return reserve(mesh.num_points() * bytesPerPoint) && Decoder::DecodeAllAttributes();
    }

private:
    bool reserve(uint64_t bytes) {
        _bytes += bytes;
        _fileBytes += bytes;
        if (_bytes > kMaxBytes || _fileBytes > kMaxFileBytes) {
            _reason = "the mesh is too large";
            return false;
        }
        return true;
    }

    size_t _faces, _points;
    uint64_t _bytes;
    uint64_t &_fileBytes;
    std::string _reason;
};

using EdgebreakerDecoder = CheckedDecoder<draco::MeshEdgebreakerDecoder, readEdgebreakerCounts>;
using SequentialDecoder = CheckedDecoder<draco::MeshSequentialDecoder, readSequentialCounts>;

bool decodeMesh(draco::DecoderBuffer buffer, size_t faces, size_t points, uint64_t decodedBytes, uint64_t &fileBytes,
                draco::Mesh &outMesh, std::string &outError) {
    draco::DecoderBuffer headerBuffer = buffer;
    draco::DracoHeader header;
    const draco::Status status = draco::PointCloudDecoder::DecodeHeader(&headerBuffer, &header);
    if (!status.ok()) {
        outError = status.error_msg_string();
        return false;
    }

    bool decoded;
    if (header.encoder_method == draco::MESH_EDGEBREAKER_ENCODING) {
        decoded = EdgebreakerDecoder(faces, points, decodedBytes, fileBytes).decode(buffer, outMesh, outError);
    } else if (header.encoder_method == draco::MESH_SEQUENTIAL_ENCODING) {
        decoded = SequentialDecoder(faces, points, decodedBytes, fileBytes).decode(buffer, outMesh, outError);
    } else {
        outError = "unknown encoding method " + std::to_string(header.encoder_method);
        return false;
    }
    if (!decoded) {
        return false;
    }

    for (draco::FaceIndex face(0); face < outMesh.num_faces(); ++face) {
        for (const draco::PointIndex &point : outMesh.face(face)) {
            if (point >= outMesh.num_points()) {
                outError = "an index is out of range";
                return false;
            }
        }
    }
    return true;
}

template <typename T>
double load(const uint8_t *data) {
    T value;
    memcpy(&value, data, sizeof(T));
    return value;
}

template <typename T>
bool store(double value, unsigned char *out) {
    if (std::numeric_limits<T>::is_integer) {
        value = std::round(value);
        // Written so that NaN fails too.
        if (!(value >= (double) std::numeric_limits<T>::lowest() && value <= (double) std::numeric_limits<T>::max())) {
            return false;
        }
    }
    const T stored = (T) value;
    memcpy(out, &stored, sizeof(T));
    return true;
}

// A Draco data type or a glTF component type: how to read it, how to write it and the largest value of
// an integer type, 0 for a float.
struct ComponentType {
    draco::DataType dracoType;
    int gltfType;
    double max;
    double (*load)(const uint8_t *);
    bool (*store)(double, unsigned char *);
};

const ComponentType kComponentTypes[] = {
    { draco::DT_INT8,    TINYGLTF_COMPONENT_TYPE_BYTE,           INT8_MAX,   load<int8_t>,   store<int8_t> },
    { draco::DT_UINT8,   TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE,  UINT8_MAX,  load<uint8_t>,  store<uint8_t> },
    { draco::DT_INT16,   TINYGLTF_COMPONENT_TYPE_SHORT,          INT16_MAX,  load<int16_t>,  store<int16_t> },
    { draco::DT_UINT16,  TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT, UINT16_MAX, load<uint16_t>, store<uint16_t> },
    { draco::DT_INT32,   TINYGLTF_COMPONENT_TYPE_INT,            INT32_MAX,  load<int32_t>,  store<int32_t> },
    { draco::DT_UINT32,  TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT,   UINT32_MAX, load<uint32_t>, store<uint32_t> },
    { draco::DT_FLOAT32, TINYGLTF_COMPONENT_TYPE_FLOAT,          0,          load<float>,    store<float> },
};

// The factor from a stored value of one type to a stored value of another. Two integer types are only
// rescaled when both are normalized.
double getScale(const ComponentType &from, bool fromNormalized, const ComponentType &to, bool toNormalized) {
    if (from.max > 0 && to.max > 0) {
        return fromNormalized && toNormalized ? to.max / from.max : 1;
    }
    if (from.max > 0) {
        return fromNormalized ? 1 / from.max : 1;
    }
    return to.max > 0 && toNormalized ? to.max : 1;
}

// Reads one attribute into the type its accessor declares, each element padded to four bytes.
bool readAttribute(const draco::Mesh &mesh, const draco::PointAttribute &attribute, const tinygltf::Accessor &accessor,
                   size_t stride, std::vector<unsigned char> &outData, std::string &outError) {
    const ComponentType *from = nullptr, *to = nullptr;
    for (const ComponentType &type : kComponentTypes) {
        from = type.dracoType == attribute.data_type() ? &type : from;
        to = type.gltfType == accessor.componentType ? &type : to;
    }
    const int components = attribute.num_components();
    if (!from || !to || components != tinygltf::GetTypeSizeInBytes(accessor.type)) {
        outError = "its type does not match the accessor";
        return false;
    }

    const size_t fromSize = draco::DataTypeLength(attribute.data_type());
    const size_t toSize = tinygltf::GetComponentSizeInBytes(accessor.componentType);
    if (attribute.byte_offset() != 0 || attribute.byte_stride() != (int64_t) (fromSize * components) ||
        attribute.buffer()->data_size() < attribute.size() * fromSize * components ||
        (!attribute.is_mapping_identity() && attribute.indices_map_size() < mesh.num_points())) {
        outError = "its data is incomplete";
        return false;
    }

    const double scale = getScale(*from, attribute.normalized(), *to, accessor.normalized);
    outData.assign(mesh.num_points() * stride, 0);
    for (draco::PointIndex point(0); point < mesh.num_points(); ++point) {
        const draco::AttributeValueIndex value = attribute.mapped_index(point);
        if (value >= attribute.size()) {
            outError = "a vertex has no value";
            return false;
        }
        const uint8_t *in = attribute.GetAddress(value);
        unsigned char *out = outData.data() + point.value() * stride;
        if (from == to) {
            memcpy(out, in, fromSize * components);
            continue;
        }
        for (int i = 0; i < components; i++) {
            if (!to->store(from->load(in + i * fromSize) * scale, out + i * toSize)) {
                outError = "a value does not fit the accessor's component type";
                return false;
            }
        }
    }
    return true;
}

bool readIndices(const draco::Mesh &mesh, const tinygltf::Accessor &accessor, std::vector<unsigned char> &outData,
                 std::string &outError) {
    bool (*storeIndex)(double, unsigned char *);
    switch (accessor.componentType) {
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:  storeIndex = store<uint8_t>; break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: storeIndex = store<uint16_t>; break;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:   storeIndex = store<uint32_t>; break;
        default:
            outError = "the index accessor has an invalid component type";
            return false;
    }

    const size_t size = tinygltf::GetComponentSizeInBytes(accessor.componentType);
    outData.resize(mesh.num_faces() * 3 * size);
    unsigned char *out = outData.data();
    for (draco::FaceIndex face(0); face < mesh.num_faces(); ++face) {
        for (const draco::PointIndex &point : mesh.face(face)) {
            if (!storeIndex(point.value(), out)) {
                outError = "an index does not fit the accessor's component type";
                return false;
            }
            out += size;
        }
    }
    return true;
}

/*
 What the pass adds to the model, kept apart until every mesh is decoded: an index in the file that is out
 of range must not turn valid because the model grew.
 */
struct DecodedData {
    std::vector<tinygltf::Buffer> buffers;
    std::vector<tinygltf::BufferView> bufferViews;
    std::vector<tinygltf::Accessor> accessors;
    // What the data takes, and what decoding all of it took.
    uint64_t bytes = 0, fileBytes = 0;

    // Adds a copy of an accessor that reads the data given, and returns its index in the model. The
    // original stays as it is: another primitive may use it with other compressed data.
    int add(const tinygltf::Model &model, const tinygltf::Accessor &original, size_t count,
            std::vector<unsigned char> data, size_t stride, int target) {
        tinygltf::BufferView view;
        view.buffer = (int) (model.buffers.size() + buffers.size());
        view.byteLength = data.size();
        view.byteStride = stride;
        view.target = target;

        tinygltf::Accessor accessor = original;
        accessor.bufferView = (int) (model.bufferViews.size() + bufferViews.size());
        accessor.byteOffset = 0;
        accessor.count = count;

        buffers.emplace_back();
        buffers.back().data = std::move(data);
        bufferViews.push_back(view);
        accessors.push_back(accessor);
        return (int) (model.accessors.size() + accessors.size() - 1);
    }

    void moveTo(tinygltf::Model &model) {
        std::move(buffers.begin(), buffers.end(), std::back_inserter(model.buffers));
        model.bufferViews.insert(model.bufferViews.end(), bufferViews.begin(), bufferViews.end());
        model.accessors.insert(model.accessors.end(), accessors.begin(), accessors.end());
    }
};

const tinygltf::Accessor *getAccessor(const tinygltf::Model &model, int index) {
    return index >= 0 && index < (int) model.accessors.size() ? &model.accessors[index] : nullptr;
}

// The integer under the key, or -1.
int getInt(const tinygltf::Value &object, const std::string &key) {
    if (!object.Has(key) || !object.Get(key).IsInt()) {
        return -1;
    }
    return object.Get(key).Get<int>();
}

const tinygltf::Value &getExtension(const tinygltf::Primitive &primitive) {
    return primitive.extensions.find(kDracoExtension)->second;
}

bool hasUncompressedData(const tinygltf::Model &model, const tinygltf::Primitive &primitive) {
    const tinygltf::Accessor *indices = getAccessor(model, primitive.indices);
    if (primitive.indices >= 0 && (!indices || indices->bufferView < 0)) {
        return false;
    }
    for (const auto &attribute : primitive.attributes) {
        const tinygltf::Accessor *accessor = getAccessor(model, attribute.second);
        if (!accessor || accessor->bufferView < 0) {
            return false;
        }
    }
    return true;
}

// Decodes one compressed bufferView for all the primitives that use it.
bool decodeBufferView(const tinygltf::Model &model, int viewIndex, const std::vector<tinygltf::Primitive *> &primitives,
                      DecodedData &decodedData, std::string &outError) {
    if (viewIndex < 0 || viewIndex >= (int) model.bufferViews.size()) {
        outError = "the bufferView is out of range";
        return false;
    }
    const tinygltf::BufferView &view = model.bufferViews[viewIndex];
    if (view.buffer < 0 || view.buffer >= (int) model.buffers.size()) {
        outError = "the buffer is out of range";
        return false;
    }
    const std::vector<unsigned char> &compressed = model.buffers[view.buffer].data;
    if (view.byteOffset > compressed.size() || view.byteLength > compressed.size() - view.byteOffset) {
        outError = "the bufferView is outside its buffer";
        return false;
    }

    std::unique_ptr<draco::Mesh> mesh;
    // The accessors already added, by unique id (-1 for the indices) and original accessor.
    std::map<std::pair<int, int>, int> added;

    for (tinygltf::Primitive *primitive : primitives) {
        // A strip is decoded to a list of triangles too, so its index count says nothing about theirs.
        const bool strip = primitive->mode == TINYGLTF_MODE_TRIANGLE_STRIP;
        if (!strip && primitive->mode != TINYGLTF_MODE_TRIANGLES) {
            outError = "only triangles can be compressed";
            return false;
        }
        const tinygltf::Accessor *indices = getAccessor(model, primitive->indices);
        if (!indices || indices->type != TINYGLTF_TYPE_SCALAR || (!strip && (indices->count == 0 || indices->count % 3 != 0))) {
            outError = "the index accessor is missing or invalid";
            return false;
        }

        const tinygltf::Value &ids = getExtension(*primitive).Get("attributes");
        bool anyAttribute = false;
        // The attributes and morph targets that stay as they are, for the same vertices.
        std::vector<int> uncompressed;
        for (const std::map<std::string, int> &target : primitive->targets) {
            for (const auto &entry : target) {
                uncompressed.push_back(entry.second);
            }
        }
        for (auto &entry : primitive->attributes) {
            if (!ids.Has(entry.first)) {
                uncompressed.push_back(entry.second);
                continue;
            }
            const tinygltf::Accessor *accessor = getAccessor(model, entry.second);
            const int id = getInt(ids, entry.first);
            if (!accessor || id < 0) {
                outError = entry.first + " has no valid accessor or id";
                return false;
            }
            if (!mesh) {
                draco::DecoderBuffer buffer;
                buffer.Init((const char *) compressed.data() + view.byteOffset, view.byteLength);
                mesh.reset(new draco::Mesh());
                if (!decodeMesh(buffer, strip ? 0 : indices->count / 3, accessor->count, decodedData.bytes,
                                decodedData.fileBytes, *mesh, outError)) {
                    return false;
                }
            }
            if (accessor->count != mesh->num_points()) {
                outError = entry.first + " has another number of vertices than the data";
                return false;
            }

            const std::pair<int, int> key(id, entry.second);
            if (!added.count(key)) {
                const draco::PointAttribute *attribute = mesh->GetAttributeByUniqueId(id);
                if (!attribute) {
                    outError = "there is no attribute with the id of " + entry.first;
                    return false;
                }
                const int size = tinygltf::GetComponentSizeInBytes(accessor->componentType) * tinygltf::GetTypeSizeInBytes(accessor->type);
                const size_t stride = (std::max(size, 0) + 3) / 4 * 4;
                decodedData.bytes += (uint64_t) stride * mesh->num_points();
                std::vector<unsigned char> data;
                if (decodedData.bytes > kMaxBytes) {
                    outError = "the file is too large";
                    return false;
                }
                if (!readAttribute(*mesh, *attribute, *accessor, stride, data, outError)) {
                    outError = entry.first + ": " + outError;
                    return false;
                }
                added[key] = decodedData.add(model, *accessor, mesh->num_points(), std::move(data), stride, TINYGLTF_TARGET_ARRAY_BUFFER);
            }
            entry.second = added[key];
            anyAttribute = true;
        }
        if (!anyAttribute) {
            outError = "the extension lists no attribute of the primitive";
            return false;
        }
        for (int index : uncompressed) {
            const tinygltf::Accessor *accessor = getAccessor(model, index);
            if (!accessor || accessor->count != mesh->num_points()) {
                outError = "an uncompressed attribute has another number of vertices than the data";
                return false;
            }
        }

        const size_t indexCount = (size_t) mesh->num_faces() * 3;
        if (!strip && indices->count != indexCount) {
            outError = "the index accessor has another number of indices than the data";
            return false;
        }
        const std::pair<int, int> key(-1, primitive->indices);
        if (!added.count(key)) {
            decodedData.bytes += (uint64_t) indexCount * 4;
            std::vector<unsigned char> data;
            if (decodedData.bytes > kMaxBytes) {
                outError = "the file is too large";
                return false;
            }
            if (!readIndices(*mesh, *indices, data, outError)) {
                return false;
            }
            added[key] = decodedData.add(model, *indices, indexCount, std::move(data), 0, TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER);
        }

        primitive->indices = added[key];
        primitive->mode = TINYGLTF_MODE_TRIANGLES;
    }
    return true;
}

}  // namespace
#pragma GCC visibility pop

bool decodeDracoMeshes(tinygltf::Model &model, std::string &outError) {
    const std::vector<std::string> &extensions = model.extensionsRequired;
    const bool required = std::find(extensions.begin(), extensions.end(), kDracoExtension) != extensions.end();

    std::map<int, std::vector<tinygltf::Primitive *>> primitives;
    for (tinygltf::Mesh &mesh : model.meshes) {
        for (tinygltf::Primitive &primitive : mesh.primitives) {
            if (!primitive.extensions.count(kDracoExtension) || (!required && hasUncompressedData(model, primitive))) {
                continue;
            }
            if (!getExtension(primitive).Has("attributes")) {
                outError = "the extension has no attributes";
                return false;
            }
            primitives[getInt(getExtension(primitive), "bufferView")].push_back(&primitive);
        }
    }

    DecodedData decodedData;
    for (const auto &entry : primitives) {
        if (!decodeBufferView(model, entry.first, entry.second, decodedData, outError)) {
            outError = "bufferView " + std::to_string(entry.first) + ": " + outError;
            return false;
        }
    }
    decodedData.moveTo(model);
    return true;
}
