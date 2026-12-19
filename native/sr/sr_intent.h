// The draw-intent reducer of the conformance design (docs/studiorender-rewrite.md 5.1): turns the stream of downstream calls
// (matrix loads, bone palette loads, binds, mesh draws) into what was drawn, independent of how the draws were organised.
//
// An intent is one material plus the set of world-space triangles drawn with it between beginGroup() and endGroup(). Each
// triangle is skinned on the CPU from the vertex data and bone matrices the downstream calls carried, then hashed over the
// world-space positions and normals of its three corners. A triangle's hash does not depend on which corner comes first, and
// the group's hash is the sum of its triangles' hashes, so splitting a model into other strips, base-vertex draws, other palette
// slots or another draw order gives the same intent. A wrong vertex, weight, bone matrix or material changes it.
#pragma once
#include "gmod/studio_gmod.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace sr {

// One vertex of a static mesh as the downstream calls deliver it. Bones are palette slots, weights follow the slots.
struct MeshVertex {
    Vec3 position{}, normal{};
    uint8_t numBones = 0;
    uint8_t bone[kMaxBonesPerVertex]{};
    float weight[kMaxBonesPerVertex]{};
};

struct MeshGeometry {
    uint64_t vertexFormat = 0;
    std::vector<MeshVertex> vertices;
    std::vector<uint16_t> indices;
};

enum class Primitive : int { TriangleList = 2, TriangleStrip = 3 };   // MaterialPrimitiveType_t values

struct Intent {
    std::string material;
    uint64_t vertexFormat = 0;
    uint64_t triangles = 0;
    uint64_t hash = 0;

    bool operator==(const Intent& other) const {
        return material == other.material && vertexFormat == other.vertexFormat && triangles == other.triangles && hash == other.hash;
    }
    bool operator<(const Intent& other) const {
        return std::tie(material, vertexFormat, triangles, hash) < std::tie(other.material, other.vertexFormat, other.triangles, other.hash);
    }
};

class IntentReducer {
public:
    static constexpr int kPaletteSlots = 0x35;          // the last valid slot is 0x34 (stock 11400)
    static constexpr int kModelMatrixMode = 10;         // MATERIAL_MODEL

    IntentReducer() { reset(); }

    // --- downstream events, in call order
    void setMaterial(const std::string& name) { material_ = name; }
    void matrixMode(int mode) { mode_ = mode; }
    void pushMatrix() { if (mode_ == kModelMatrixMode) stack_.push_back(model_); }
    void popMatrix() { if (mode_ == kModelMatrixMode && !stack_.empty()) { model_ = stack_.back(); stack_.pop_back(); } }
    void loadIdentity() { if (mode_ == kModelMatrixMode) model_ = identity(); }
    void loadMatrix(const Matrix3x4& matrix) { if (mode_ == kModelMatrixMode) copy(model_, matrix); }
    void setNumBoneWeights(int count) { boneWeights_ = count; }
    void loadBoneMatrix(int slot, const Matrix3x4& matrix) {
        if (slot >= 0 && slot < kPaletteSlots) copy(palette_[static_cast<size_t>(slot)], matrix);
    }
    void meshCreated(const void* mesh, MeshGeometry geometry) { meshes_[mesh] = std::move(geometry); }
    void meshDestroyed(const void* mesh) { meshes_.erase(mesh); }
    void draw(const void* mesh, Primitive primitive, int firstIndex, int indexCount);

    // --- groups: one model draw
    void beginGroup() { aggregate_.clear(); }
    std::vector<Intent> endGroup() {
        std::vector<Intent> out;
        for (auto& [key, intent] : aggregate_) out.push_back(intent);
        std::sort(out.begin(), out.end());
        aggregate_.clear();
        return out;
    }

    // Draws that named a mesh or palette slot the reducer never saw; both mean the stream was incomplete.
    size_t unknownMeshDraws() const { return unknownMesh_; }
    size_t outOfRangeIndices() const { return badIndex_; }

private:
    struct Matrix { float m[3][4]; };

    std::string material_;
    int mode_ = 0;
    int boneWeights_ = 0;
    Matrix model_{};
    std::vector<Matrix> stack_;
    std::vector<Matrix> palette_;
    std::unordered_map<const void*, MeshGeometry> meshes_;
    std::map<std::pair<std::string, uint64_t>, Intent> aggregate_;
    size_t unknownMesh_ = 0, badIndex_ = 0;

    void reset() {
        model_ = identity();
        palette_.assign(kPaletteSlots, identity());
    }
    static Matrix identity() {
        Matrix matrix{};
        matrix.m[0][0] = matrix.m[1][1] = matrix.m[2][2] = 1.0f;
        return matrix;
    }
    static void copy(Matrix& to, const Matrix3x4& from) { memcpy(to.m, from, sizeof to.m); }

    static Vec3 transformPoint(const Matrix& a, const Vec3& v) {
        return {a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z + a.m[0][3],
                a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z + a.m[1][3],
                a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z + a.m[2][3]};
    }
    static Vec3 transformVector(const Matrix& a, const Vec3& v) {
        return {a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z,
                a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
                a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z};
    }
    static uint64_t mixBits(uint64_t hash, const void* bytes, size_t count) {
        const uint8_t* p = static_cast<const uint8_t*>(bytes);
        for (size_t i = 0; i < count; ++i) hash = (hash ^ p[i]) * 1099511628211ull;
        return hash;
    }

    // World position and normal of one vertex, hashed.
    uint64_t cornerHash(const MeshVertex& v) const {
        Vec3 position{}, normal{};
        if (boneWeights_ == 0 || v.numBones == 0) {
            position = transformPoint(model_, v.position);
            normal = transformVector(model_, v.normal);
        } else {
            for (int k = 0; k < std::min<int>(v.numBones, kMaxBonesPerVertex); ++k) {
                const Matrix& bone = palette_[std::min<size_t>(v.bone[k], palette_.size() - 1)];
                const Vec3 p = transformPoint(bone, v.position), n = transformVector(bone, v.normal);
                position = {position.x + v.weight[k] * p.x, position.y + v.weight[k] * p.y, position.z + v.weight[k] * p.z};
                normal = {normal.x + v.weight[k] * n.x, normal.y + v.weight[k] * n.y, normal.z + v.weight[k] * n.z};
            }
        }
        uint64_t hash = 14695981039346656037ull;
        hash = mixBits(hash, &position, sizeof position);
        return mixBits(hash, &normal, sizeof normal);
    }
};

inline void IntentReducer::draw(const void* mesh, Primitive primitive, int firstIndex, int indexCount) {
    const auto found = meshes_.find(mesh);
    if (found == meshes_.end()) {
        ++unknownMesh_;
        return;
    }
    const MeshGeometry& geometry = found->second;
    Intent& intent = aggregate_[{material_, geometry.vertexFormat}];
    intent.material = material_;
    intent.vertexFormat = geometry.vertexFormat;

    const auto corner = [&](int index) -> uint64_t {
        if (index < 0 || static_cast<size_t>(index) >= geometry.indices.size() || geometry.indices[static_cast<size_t>(index)] >= geometry.vertices.size()) {
            ++badIndex_;
            return 0;
        }
        return cornerHash(geometry.vertices[geometry.indices[static_cast<size_t>(index)]]);
    };
    const auto addTriangle = [&](uint64_t a, uint64_t b, uint64_t c) {
        // The three corner hashes in a cyclic order that starts at the smallest, so the corner a draw lists first does not matter.
        const uint64_t corners[3] = {a, b, c};
        const int start = static_cast<int>(std::min_element(corners, corners + 3) - corners);
        uint64_t hash = 14695981039346656037ull;
        for (int k = 0; k < 3; ++k) {
            const uint64_t value = corners[(start + k) % 3];
            hash = mixBits(hash, &value, sizeof value);
        }
        intent.hash += hash;
        ++intent.triangles;
    };

    if (primitive == Primitive::TriangleList) {
        for (int i = 0; i + 2 < indexCount; i += 3) addTriangle(corner(firstIndex + i), corner(firstIndex + i + 1), corner(firstIndex + i + 2));
    } else {
        // A strip alternates its winding; the second triangle of each pair is listed with two corners swapped.
        for (int i = 0; i + 2 < indexCount; ++i) {
            const uint64_t a = corner(firstIndex + i), b = corner(firstIndex + i + 1), c = corner(firstIndex + i + 2);
            if (i % 2 == 0) addTriangle(a, b, c);
            else addTriangle(b, a, c);
        }
    }
}

}   // namespace sr
