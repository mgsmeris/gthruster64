// Offline tests of phase 2 of the studiorender rewrite (docs/studiorender-rewrite.md 6, 9.5): the model data build,
// the bone restriping, the merged vertex and index buffers and the published hardware data, on every model of the
// game's packs.
//
//   modeltest.exe [--game <Garry's Mod folder>] [--models <n>] [--threads <n>]
//
// Per model and per palette size (the stock 53 slots, and 12 to force the restriping on every skinned model):
//   build        prepareModel succeeds; every range, palette slot and index lies inside what it refers to
//   content      the triangles in the uncompressed buffers equal the triangles of the .vtx and .vvd, group by group
//   skinning     skinning the buffers' vertices through their palettes gives the CPU skin of the source vertices
//   compression  the compressed layout decodes to the uncompressed one within the codec's quantisation
//   publish      finishModel fills the studiohwdata_t and takes one reference per material and loaded LOD, unloadModel releases every
//                geometry and every reference
// Exit code 0 when every check holds; a missing install is reported and fails.
#include "corpus.h"
#include "flex.h"
#include "model_finish.h"
#include "sr_fake_geometry.h"
#include "sr_test_compare.h"

#define NOMINMAX
#include <windows.h>
#undef near

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <string>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>

namespace {

using namespace sr;

// The UBYTE4 normal has 63 steps per octant coordinate; its worst error measured on the corpus is about 3.8 degrees.
constexpr float kMaxQuantisedNormalAngle = 4.5f;

// ---------------------------------------------------------------------------------------------------------------
// Report

struct Totals {
    size_t models = 0, buildFailures = 0, structureFailures = 0, contentFailures = 0, skinFailures = 0, compressionFailures = 0, publishFailures = 0;
    size_t flexFailures = 0, flexModels = 0, flexConvertedModels = 0, orderFailures = 0, extraFailures = 0, flexSumFailures = 0;
    size_t rangeMorphs = 0, rangeMorphFailures = 0, mostFlexRecords = 0, mostRangeTargets = 0, mostRangeVertices = 0;
    uint64_t activeFlexes = 0;
    size_t eyeModels = 0, eyesWithoutMesh = 0, remapModels = 0, remapOverflows = 0;
    uint64_t decalVertices = 0;
    uint64_t joinedRanges = 0;   // draw ranges that differ from the one before in slot 0 only
    uint64_t greedyRanges = 0, sequentialRanges = 0;   // draw ranges of the models that need a non-identity palette, by palette order
    uint64_t flexDeltas = 0;
    size_t lodSanityFailures = 0, meshIdMismatches = 0, tristrips = 0, weightSumOdd = 0;
    uint64_t groups = 0, ranges = 0, stockStrips = 0, sourceVertices = 0, builtVertices = 0, triangles = 0;
    size_t modelsWithPalettes = 0, palettes = 0, maxPalettes = 0, geometries = 0;
    uint64_t vertexBytes = 0, indexBytes = 0;
    double buildSeconds = 0, finishSeconds = 0;
    double worstSkinError = 0, worstNormalAngle = 0;
    std::vector<std::string> lines;

    void add(const Totals& other) {
        models += other.models; buildFailures += other.buildFailures; structureFailures += other.structureFailures;
        contentFailures += other.contentFailures; skinFailures += other.skinFailures; compressionFailures += other.compressionFailures;
        publishFailures += other.publishFailures; lodSanityFailures += other.lodSanityFailures; meshIdMismatches += other.meshIdMismatches;
        tristrips += other.tristrips; weightSumOdd += other.weightSumOdd;
        flexSumFailures += other.flexSumFailures; activeFlexes += other.activeFlexes;
        rangeMorphs += other.rangeMorphs; rangeMorphFailures += other.rangeMorphFailures; mostFlexRecords = std::max(mostFlexRecords, other.mostFlexRecords);
        mostRangeTargets = std::max(mostRangeTargets, other.mostRangeTargets); mostRangeVertices = std::max(mostRangeVertices, other.mostRangeVertices);
        extraFailures += other.extraFailures; eyeModels += other.eyeModels; eyesWithoutMesh += other.eyesWithoutMesh; remapModels += other.remapModels;
        remapOverflows += other.remapOverflows; decalVertices += other.decalVertices;
        orderFailures += other.orderFailures; greedyRanges += other.greedyRanges; joinedRanges += other.joinedRanges; sequentialRanges += other.sequentialRanges;
        flexFailures += other.flexFailures; flexModels += other.flexModels; flexConvertedModels += other.flexConvertedModels; flexDeltas += other.flexDeltas;
        groups += other.groups; ranges += other.ranges; stockStrips += other.stockStrips;
        sourceVertices += other.sourceVertices; builtVertices += other.builtVertices; triangles += other.triangles;
        modelsWithPalettes += other.modelsWithPalettes; palettes += other.palettes; maxPalettes = std::max(maxPalettes, other.maxPalettes);
        geometries += other.geometries; vertexBytes += other.vertexBytes; indexBytes += other.indexBytes;
        buildSeconds += other.buildSeconds; finishSeconds += other.finishSeconds;
        worstSkinError = std::max(worstSkinError, other.worstSkinError);
        worstNormalAngle = std::max(worstNormalAngle, other.worstNormalAngle);
        for (const std::string& line : other.lines)
            if (lines.size() < 30) lines.push_back(line);
    }
};

std::string text(const char* format, ...) {
    char buffer[400];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    return buffer;
}

// ---------------------------------------------------------------------------------------------------------------
// The oracle: the model's triangles read straight from the three files, in the build's group order.

struct Corner {
    SourceVertex vertex;     // bone[] are model bones
};
struct SourceTriangle {
    Corner corner[3];
};
struct SourceGroup {
    std::vector<SourceTriangle> triangles;
};

class Oracle {
public:
    Oracle(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx) : mdl_(mdl), vvd_(vvd), vtx_(vtx) {
        int64_t count = 0;
        vertices_ = vvd.vertices(&count);
        tangents_ = vvd.tangents(&count);
        if (vvd.header().numFixups == 0) {
            raw_.resize(static_cast<size_t>(count));
            for (size_t i = 0; i < raw_.size(); ++i) raw_[i] = static_cast<uint32_t>(i);
        }
        for (int i = 0; i < vvd.header().numFixups; ++i) {
            const VvdFixup* fixup = vvd.fixup(i);
            for (int v = 0; v < fixup->numVertexes; ++v) raw_.push_back(static_cast<uint32_t>(fixup->sourceVertexId + v));
        }
    }

    size_t tristrips = 0, stockStrips = 0;

    // Groups of one LOD in the order prepareModel emits them.
    std::vector<SourceGroup> lod(int lodIndex) {
        std::vector<SourceGroup> groups;
        const MdlHeader& header = mdl_.header();
        for (int b = 0; b < header.numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = mdl_.bodyPart(b);
            const VtxBodyPart* vtxBodyPart = vtx_.bodyPart(b);
            for (int m = 0; m < bodyPart->numModels; ++m) {
                const MdlModel* model = mdl_.model(*bodyPart, m);
                const VtxModelLod* vtxLod = vtx_.lod(*vtx_.model(*vtxBodyPart, m), lodIndex);
                for (int k = 0; k < model->numMeshes; ++k) {
                    const MdlMesh* mesh = mdl_.mesh(*model, k);
                    const VtxMesh* vtxMesh = vtx_.mesh(*vtxLod, k);
                    for (int g = 0; g < vtxMesh->numStripGroups; ++g) {
                        const VtxStripGroup* group = vtx_.stripGroup(*vtxMesh, g);
                        groups.push_back(buildGroup(*model, *mesh, *group));
                    }
                }
            }
        }
        return groups;
    }

private:
    SourceGroup buildGroup(const MdlModel& model, const MdlMesh& mesh, const VtxStripGroup& group) {
        const VtxVertex* vtxVertices = vtx_.vertices(group);
        const VtxIndex* indices = vtx_.indices(group);
        std::vector<SourceVertex> vertices(static_cast<size_t>(group.numVerts));
        for (int i = 0; i < group.numVerts; ++i) {
            const uint32_t raw = raw_[static_cast<size_t>(model.vertexIndex / 48 + mesh.vertexOffset + vtxVertices[i].origMeshVertId)];
            const VvdVertex& file = vertices_[raw];
            SourceVertex& v = vertices[static_cast<size_t>(i)];
            v = {};
            v.position = file.position;
            v.normal = file.normal;
            v.tangent = tangents_ ? tangents_[raw] : Vec4{0, 0, 0, 1};
            v.u = file.u;
            v.v = file.v;
            v.numBones = static_cast<uint8_t>(std::clamp<int>(file.numBones, 1, 3));
            for (int k = 0; k < v.numBones; ++k) {
                v.bone[k] = static_cast<uint8_t>(file.bone[k]);
                v.weight[k] = file.numBones ? file.weight[k] : 1.0f;
            }
        }
        SourceGroup result;
        stockStrips += static_cast<size_t>(group.numStrips);
        for (int s = 0; s < group.numStrips; ++s) {
            const VtxStrip* strip = vtx_.strip(group, s);
            if (strip->flags & kStripTriStrip) {
                ++tristrips;
                continue;
            }
            for (int i = 0; i + 2 < strip->numIndices; i += 3) {
                SourceTriangle triangle;
                for (int c = 0; c < 3; ++c) triangle.corner[c].vertex = vertices[indices[strip->indexOffset + i + c].value];
                result.triangles.push_back(triangle);
            }
        }
        return result;
    }

    const MdlView& mdl_;
    const VvdView& vvd_;
    const VtxView& vtx_;
    const VvdVertex* vertices_ = nullptr;
    const Vec4* tangents_ = nullptr;
    std::vector<uint32_t> raw_;
};

// ---------------------------------------------------------------------------------------------------------------
// Triangle keys and skinning

uint64_t hashBytes(uint64_t hash, const void* data, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

uint64_t cornerKey(const SourceVertex& v) {
    uint64_t hash = 14695981039346656037ull;
    hash = hashBytes(hash, &v.position, sizeof(v.position));
    hash = hashBytes(hash, &v.normal, sizeof(v.normal));
    hash = hashBytes(hash, &v.tangent, sizeof(v.tangent));
    hash = hashBytes(hash, &v.u, sizeof(v.u));
    return hashBytes(hash, &v.v, sizeof(v.v));
}

uint64_t triangleKey(const SourceVertex& a, const SourceVertex& b, const SourceVertex& c) {
    uint64_t hash = 14695981039346656037ull;
    for (const SourceVertex* v : {&a, &b, &c}) {
        const uint64_t key = cornerKey(*v);
        hash = hashBytes(hash, &key, sizeof(key));
    }
    return hash;
}

struct BoneMatrix {
    float m[3][4];
};
struct Pose {
    std::vector<BoneMatrix> bones;
};

Pose randomPose(int boneCount, std::mt19937& random) {
    std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
    Pose pose;
    pose.bones.resize(static_cast<size_t>(boneCount));
    for (BoneMatrix& bone : pose.bones) {
        float(&matrix)[3][4] = bone.m;
        float q[4] = {unit(random), unit(random), unit(random), unit(random) + 1.5f};
        const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        for (float& value : q) value /= length;
        const float x = q[0], y = q[1], z = q[2], w = q[3];
        const float rotation[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                                      {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                                      {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) matrix[r][c] = rotation[r][c];
            matrix[r][3] = unit(random) * 64.0f;
        }
    }
    return pose;
}

Vec3 transformPoint(const BoneMatrix& bone, const Vec3& p) {
    const float(&m)[3][4] = bone.m;
    return {m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3], m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3],
            m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z + m[2][3]};
}
Vec3 transformVector(const BoneMatrix& bone, const Vec3& p) {
    const float(&m)[3][4] = bone.m;
    return {m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z, m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z, m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z};
}

struct Skinned {
    Vec3 position, normal;
};

// `boneOf(k)` gives the model bone of weight k; `weight[k]` are the weights, `count` how many entries are used.
template <class BoneOf>
Skinned skin(const Pose& pose, const SourceVertex& v, int count, BoneOf boneOf, const float* weight) {
    Skinned out{};
    for (int k = 0; k < count; ++k) {
        const BoneMatrix& m = pose.bones[boneOf(k)];
        const Vec3 p = transformPoint(m, v.position), n = transformVector(m, v.normal);
        out.position = {out.position.x + weight[k] * p.x, out.position.y + weight[k] * p.y, out.position.z + weight[k] * p.z};
        out.normal = {out.normal.x + weight[k] * n.x, out.normal.y + weight[k] * n.y, out.normal.z + weight[k] * n.z};
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// What the buffers hold, read back

struct DecodedTriangle {
    uint64_t key;
    Skinned corner[3];
};

class BlobReader {
public:
    BlobReader(const GeometryBlob& blob, const ModelData& data) : blob_(blob), data_(data) {}

    // Triangles of one blob group, skinned by `pose`.
    std::vector<DecodedTriangle> triangles(const BlobGroup& group, const Pose& pose) const {
        std::vector<DecodedTriangle> result;
        const uint16_t* indices = reinterpret_cast<const uint16_t*>(blob_.bytes.data() + blob_.indexOffset);
        for (uint32_t r = 0; r < group.numRanges; ++r) {
            const BlobRange& range = blob_.ranges[group.firstRange + r];
            for (uint32_t i = 0; i + 2 < range.indexCount; i += 3) {
                SourceVertex vertex[3];
                DecodedTriangle triangle;
                for (int c = 0; c < 3; ++c) {
                    vertex[c] = unpackVertex(blob_.layout, blob_.bytes.data() + (size_t{range.baseVertex} + indices[range.firstIndex + i + c]) * blob_.layout.stride);
                    triangle.corner[c] = skinOutput(range, vertex[c], pose);
                }
                triangle.key = triangleKey(vertex[0], vertex[1], vertex[2]);
                result.push_back(triangle);
            }
        }
        return result;
    }

    Skinned skinOutput(const BlobRange& range, const SourceVertex& v, const Pose& pose) const {
        if (range.palette == kNoPalette) {
            const float weight = 1.0f;
            return skin(pose, v, 1, [](int) { return 0; }, &weight);
        }
        const std::vector<uint16_t>& palette = data_.palettes[range.palette].bones;
        return skin(pose, v, 3, [&](int k) { return static_cast<size_t>(palette[v.bone[k]]); }, v.weight);
    }

    const GeometryBlob& blob() const { return blob_; }

private:
    const GeometryBlob& blob_;
    const ModelData& data_;
};

bool near(const Vec3& a, const Vec3& b, float tolerance) {
    return std::fabs(a.x - b.x) <= tolerance && std::fabs(a.y - b.y) <= tolerance && std::fabs(a.z - b.z) <= tolerance;
}

// ---------------------------------------------------------------------------------------------------------------
// One model

struct ModelUnderTest {
    std::string path;
    ModelFiles files;
    MdlView mdl;
    VvdView vvd;
    VtxView vtx;
};

class ModelTest {
public:
    ModelTest(ModelUnderTest& model, int hardwareBones, unsigned seed, Totals* totals) : m_(model), hardwareBones_(hardwareBones), random_(seed), t_(totals) {}

    void run() {
        ++t_->models;
        BuildOptions options;
        options.hardwareBones = hardwareBones_;
        options.keepDecalGeometry = true;
        std::string error;
        const auto start = std::chrono::steady_clock::now();
        const bool built = prepareModel(m_.mdl, m_.vvd, m_.vtx, options, &data_, &error);
        t_->buildSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (!built) {
            ++t_->buildFailures;
            note("build", error);
            return;
        }
        if (!checkStructure()) return;
        checkMeshIds();
        checkLodSanity();
        checkTriangleOrder();
        checkEyesAndDecals();
        checkFlexAccumulation();
        checkRangeMorphs();
        checkContentAndSkinning();
        checkCompression();
        checkPublish();
    }

private:
    void note(const char* what, const std::string& detail) {
        if (t_->lines.size() < 30) t_->lines.push_back(text("%s (hw %d) %s: %s", m_.path.c_str(), hardwareBones_, what, detail.c_str()));
    }

    bool checkStructure() {
        const int bones = data_.numBones;
        bool flexed = false;
        for (const GroupData& group : data_.lods[static_cast<size_t>(data_.rootLod)].groups) flexed = flexed || (group.flags & kGroupFlexed);
        if (flexed) {
            ++t_->flexModels;
            if (m_.mdl.header().flags & 0x4000) ++t_->flexConvertedModels;
        }
        t_->palettes += data_.palettes.size();
        t_->maxPalettes = std::max(t_->maxPalettes, data_.palettes.size());
        for (const BonePalette& palette : data_.palettes) {
            if (palette.bones.size() > static_cast<size_t>(hardwareBones_)) {
                ++t_->structureFailures;
                note("structure", "palette larger than the hardware");
                return false;
            }
            for (const uint16_t bone : palette.bones)
                if (bone >= bones) {
                    ++t_->structureFailures;
                    note("structure", "palette bone outside the model");
                    return false;
                }
        }
        if (std::any_of(data_.palettes.begin(), data_.palettes.end(), [&](const BonePalette& palette) { return palette.bones.size() != static_cast<size_t>(bones) + 1; })) ++t_->modelsWithPalettes;

        for (int l = data_.rootLod; l < data_.numLods; ++l) {
            const LodData& lod = data_.lods[static_cast<size_t>(l)];
            t_->groups += lod.groups.size();
            t_->ranges += lod.ranges.size();
            for (const GroupData& group : lod.groups) {
                uint64_t indexTotal = 0;
                for (uint32_t r = 0; r < group.numRanges; ++r) {
                    const DrawRange& range = lod.ranges[group.firstRange + r];
                    indexTotal += range.indexCount;
                    if (range.indexCount % 3 != 0 || range.baseVertex < group.firstVertex || range.baseVertex >= group.firstVertex + std::max(group.vertexCount, 1u) ||
                        (range.palette != kNoPalette && range.palette >= data_.palettes.size()) || range.firstIndex + range.indexCount > lod.indices.size()) {
                        ++t_->structureFailures;
                        note("structure", "range outside its group");
                        return false;
                    }
                    // Ranges with one base vertex are drawn as one where slot 0 does not matter: they follow each other and skin alike.
                    if (r > 0 && range.baseVertex == lod.ranges[group.firstRange + r - 1].baseVertex) {
                        const DrawRange& before = lod.ranges[group.firstRange + r - 1];
                        const auto tail = [&](const DrawRange& of) { return std::vector<uint16_t>(data_.palettes[of.palette].bones.begin() + 1, data_.palettes[of.palette].bones.end()); };
                        ++t_->joinedRanges;
                        if (range.palette == kNoPalette || range.firstIndex != before.firstIndex + before.indexCount || range.weightClass != before.weightClass ||
                            data_.palettes[range.palette].skinning != data_.palettes[before.palette].skinning || tail(range) != tail(before)) {
                            ++t_->structureFailures;
                            note("structure", "ranges with one base vertex cannot be drawn as one");
                            return false;
                        }
                    }
                    const size_t paletteSize = range.palette == kNoPalette ? 1 : data_.palettes[range.palette].bones.size();
                    for (uint32_t i = 0; i < range.indexCount; ++i) {
                        const uint32_t index = range.baseVertex + lod.indices[range.firstIndex + i];
                        if (index >= group.firstVertex + group.vertexCount) {
                            ++t_->structureFailures;
                            note("structure", "index outside the group's vertices");
                            return false;
                        }
                        const SourceVertex& vertex = lod.vertices[index];
                        float sum = 0;
                        for (int k = 0; k < vertex.numBones; ++k) {
                            if (vertex.bone[k] >= paletteSize) {
                                ++t_->structureFailures;
                                note("structure", "bone slot outside the palette");
                                return false;
                            }
                            sum += vertex.weight[k];
                        }
                        if (std::fabs(sum - 1.0f) > 0.02f) ++t_->weightSumOdd;
                    }
                }
                if (!checkFlexes(lod, group)) return false;
                if (indexTotal != uint64_t{group.triangleCount} * 3) {
                    ++t_->structureFailures;
                    note("structure", "ranges do not hold the group's triangles");
                    return false;
                }
            }
        }
        t_->sourceVertices += data_.sourceVertices;
        t_->builtVertices += data_.builtVertices;
        t_->triangles += data_.sourceTriangles;
        return true;
    }

    // Flex deltas: on vertices of their group, sorted by flex, finite and of a size a vertex animation can have.
    bool checkFlexes(const LodData& lod, const GroupData& group) {
        t_->flexDeltas += group.numFlexDeltas;
        float previous = -1;
        for (uint32_t i = 0; i < group.numFlexDeltas; ++i) {
            const FlexDelta& delta = lod.flexDeltas[group.firstFlexDelta + i];
            const float magnitude = std::max({std::fabs(delta.position.x), std::fabs(delta.position.y), std::fabs(delta.position.z), std::fabs(delta.normal.x),
                                              std::fabs(delta.normal.y), std::fabs(delta.normal.z), std::fabs(delta.wrinkle)});
            if (delta.vertex >= group.vertexCount || delta.record < previous || !(magnitude <= 512.0f)) {
                ++t_->flexFailures;
                note("flex", text("delta %u: vertex %u of %u, flex %u, magnitude %g", i, delta.vertex, group.vertexCount, delta.flexDesc, magnitude));
                return false;
            }
            previous = delta.record;
        }
        return (group.flags & kGroupFlexed) != 0 || group.numFlexDeltas == 0;
    }

    void checkMeshIds() {
        int sequence = 0;
        for (int b = 0; b < m_.mdl.header().numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = m_.mdl.bodyPart(b);
            for (int m = 0; m < bodyPart->numModels; ++m) {
                const MdlModel* model = m_.mdl.model(*bodyPart, m);
                for (int k = 0; k < model->numMeshes; ++k)
                    if (m_.mdl.mesh(*model, k)->meshId != sequence++) ++t_->meshIdMismatches;
            }
        }
    }

    // Lower LODs must still be the same model: their bounding boxes lie around the root LOD's.
    void extraFailure(const char* what) {
        ++t_->extraFailures;
        note("eyes/decals", what);
    }

    // Eyeball records, the decal runs and the hardware-morph decal bone remap.
    void checkEyesAndDecals() {
        int expectedEyes = 0;
        for (int b = 0; b < m_.mdl.header().numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = m_.mdl.bodyPart(b);
            for (int m = 0; bodyPart && m < bodyPart->numModels; ++m) expectedEyes += m_.mdl.model(*bodyPart, m)->numEyeballs;
        }
        if (static_cast<int>(data_.eyes.size()) != expectedEyes) return extraFailure("eyeball count");
        t_->eyeModels += expectedEyes > 0;
        for (size_t e = 0; e < data_.eyes.size(); ++e) {
            const EyeData& eye = data_.eyes[e];
            if (eye.meshId < 0) {
                ++t_->eyesWithoutMesh;
                continue;
            }
            bool drawn = false;
            for (const GroupData& group : data_.lods[static_cast<size_t>(data_.rootLod)].groups) {
                if (group.meshId != eye.meshId) continue;
                drawn = true;
                if (group.eyeball != static_cast<int32_t>(e)) return extraFailure("a group of an eye mesh does not name its eyeball");
            }
            if (!drawn) return extraFailure("the eye mesh has no group");
        }

        for (int l = data_.rootLod; l < data_.numLods; ++l) {
            const LodData& lod = data_.lods[static_cast<size_t>(l)];
            uint64_t indices = 0, vertices = 0;
            for (const GroupData& group : lod.groups) {
                vertices += group.sourceVertexCount;
                indices += group.decalIndexCount;
                if (group.firstDecalVertex + group.sourceVertexCount > lod.decalVertices.size() || group.firstDecalIndex + group.decalIndexCount > lod.decalIndices.size() || group.decalIndexCount % 3 != 0)
                    return extraFailure("decal run outside the arrays");
                for (uint32_t i = 0; i < group.decalIndexCount; ++i)
                    if (lod.decalIndices[group.firstDecalIndex + i] >= group.sourceVertexCount) return extraFailure("decal index outside the group");
            }
            if (vertices != lod.decalVertices.size() || indices != lod.decalIndices.size()) return extraFailure("decal run sizes");
            for (const DecalVertex& vertex : lod.decalVertices) {
                float sum = 0;
                for (int k = 0; k < vertex.numBones; ++k) {
                    if (vertex.bone[k] >= data_.numBones) return extraFailure("decal vertex bone outside the model");
                    sum += vertex.weight[k];
                }
                if (std::fabs(sum - 1.0f) > 0.02f) ++t_->weightSumOdd;
            }
            t_->decalVertices += lod.decalVertices.size();

            if (lod.decalBoneRemap.empty() != (lod.decalBoneCount == 0) || (lod.decalBoneCount > 0 && lod.flexDeltas.empty())) return extraFailure("decal bone remap and flexes disagree");
            std::vector<bool> used(static_cast<size_t>(lod.decalBoneCount) + 1, false);
            for (const int32_t slot : lod.decalBoneRemap) {
                if (slot < 0) continue;
                if (slot < 1 || slot > lod.decalBoneCount || used[static_cast<size_t>(slot)]) return extraFailure("decal bone slot out of range or used twice");
                used[static_cast<size_t>(slot)] = true;
            }
            for (int32_t slot = 1; slot <= lod.decalBoneCount; ++slot)
                if (!used[static_cast<size_t>(slot)]) return extraFailure("decal bone slots are not dense");
            if (l == data_.rootLod && lod.decalBoneCount > 0) ++t_->remapModels;
        }
        t_->remapOverflows += data_.decalBonesOverflow;
    }

    // The weight stage and the accumulate against a second reading of the .mdl's flex records, in double precision:
    // the sums of the position deltas of a random pose must agree mesh by mesh. (A model whose vertices are
    // duplicated across palettes, or strip groups, would count some deltas twice, so only models with one range for every group are
    // compared that also fit one palette.)
    void checkFlexAccumulation() {
        const MdlHeader& header = m_.mdl.header();
        if (header.numFlexDesc <= 0 || data_.flexRecords.empty()) return;
        if (data_.numBones >= hardwareBones_) return;
        for (const LodData& lod : data_.lods)
            for (const GroupData& group : lod.groups)
                if (group.numRanges > 1) return;
        std::uniform_real_distribution<float> dist(-0.2f, 1.2f);
        std::vector<float> current(static_cast<size_t>(header.numFlexDesc)), delayed(current.size());
        for (size_t i = 0; i < current.size(); ++i) {
            current[i] = random_() % 3 ? dist(random_) : 0.0f;
            delayed[i] = random_() % 3 ? dist(random_) : 0.0f;
        }
        const FlexWeights weights{current, delayed};
        const LodData& lod = data_.lods[static_cast<size_t>(data_.rootLod)];
        const ByteView& bytes = m_.mdl.bytes();
        const float scale = (header.flags & kStudioFlexesConverted) ? ((header.flags & kStudioVertAnimFixedPointScale) ? header.vertAnimFixedPointScale : kDefaultVertAnimScale) : 1.0f;

        int meshId = 0;
        for (int b = 0; b < header.numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = m_.mdl.bodyPart(b);
            for (int m = 0; m < bodyPart->numModels; ++m) {
                const MdlModel* model = m_.mdl.model(*bodyPart, m);
                for (int k = 0; k < model->numMeshes; ++k, ++meshId) {
                    const MdlMesh* mesh = m_.mdl.mesh(*model, k);
                    // Deltas of vertices no strip group uses are dropped by the build (nothing draws them).
                    std::vector<bool> used(static_cast<size_t>(std::max(mesh->numVertices, 1)), false);
                    const VtxBodyPart* vtxBodyPart = m_.vtx.bodyPart(b);
                    const VtxModel* vtxModel = vtxBodyPart ? m_.vtx.model(*vtxBodyPart, m) : nullptr;
                    const VtxModelLod* vtxLod = vtxModel ? m_.vtx.lod(*vtxModel, data_.rootLod) : nullptr;
                    const VtxMesh* vtxMesh = vtxLod ? m_.vtx.mesh(*vtxLod, k) : nullptr;
                    for (int g = 0; vtxMesh && g < vtxMesh->numStripGroups; ++g) {
                        const VtxStripGroup* group = m_.vtx.stripGroup(*vtxMesh, g);
                        const VtxVertex* vertices = group ? m_.vtx.vertices(*group) : nullptr;
                        for (int v = 0; vertices && v < group->numVerts; ++v)
                            if (vertices[v].origMeshVertId < used.size()) used[vertices[v].origMeshVertId] = true;
                    }
                    double expected = 0;
                    size_t expectedActive = 0;
                    for (int f = 0; f < mesh->numFlexes; ++f) {
                        const MdlFlex* flex = m_.mdl.flex(*mesh, f);
                        FlexRecord record;
                        record.flexDesc = static_cast<uint16_t>(flex->flexDesc);
                        record.flexPair = flex->flexPair;
                        record.target[0] = flex->target0; record.target[1] = flex->target1; record.target[2] = flex->target2; record.target[3] = flex->target3;
                        const FlexActivation activation = activateFlex(record, weights);
                        if (!activation.active) continue;
                        ++expectedActive;
                        const bool wrinkle = flex->vertAnimType == kVertAnimWrinkleType;
                        const size_t stride = wrinkle ? kMdlVertAnimWrinkleBytes : kMdlVertAnimBytes;
                        const uint8_t* records = bytes.array<uint8_t>(bytes.offsetOf(flex) + flex->vertIndex, int64_t{flex->numVerts} * static_cast<int64_t>(stride));
                        for (int i = 0; i < flex->numVerts; ++i) {
                            const uint8_t* r = records + i * stride;
                            const uint16_t meshVertex = static_cast<uint16_t>(r[0] | (r[1] << 8));
                            if (meshVertex >= used.size() || !used[meshVertex]) continue;
                            const double speed = r[2] / 255.0, side = r[3] / 255.0;
                            const double own = speed * (activation.weight - activation.delayedWeight) + activation.delayedWeight;
                            const double pair = speed * (activation.pairWeight - activation.pairDelayedWeight) + activation.pairDelayedWeight;
                            const double blended = (pair - own) * side + own;
                            for (int c = 0; c < 3; ++c) {
                                const uint16_t word = static_cast<uint16_t>(r[4 + c * 2] | (r[5 + c * 2] << 8));
                                const double value = (header.flags & kStudioFlexesConverted) ? static_cast<double>(static_cast<int16_t>(word)) : static_cast<double>(halfToFloat(word));
                                expected += blended * value * scale;
                            }
                        }
                    }
                    double got = 0;
                    size_t gotActive = 0;
                    for (const GroupData& group : lod.groups) {
                        if (group.meshId != meshId) continue;
                        std::vector<MorphDelta> out(group.vertexCount);
                        gotActive += accumulateFlexes({lod.flexDeltas.data() + group.firstFlexDelta, group.numFlexDeltas}, data_.flexRecords, weights, out);
                        for (const MorphDelta& delta : out) got += double{delta.position.x} + delta.position.y + delta.position.z;
                    }
                    t_->activeFlexes += gotActive;
                    if (std::fabs(got - expected) > 1e-3 * (std::fabs(expected) + 1.0) + 0.05) {
                        ++t_->flexSumFailures;
                        note("flex sum", text("mesh %d: got %g expected %g (%zu of %zu flexes active)", meshId, got, expected, gotActive, expectedActive));
                        return;
                    }
                }
            }
        }
    }

    // What the GPU adds up for a vertex from the morph of its range, against the CPU flex: every vertex a draw range of any LOD reaches.
    void checkRangeMorphs() {
        if (data_.flexRecords.empty()) return;
        constexpr int kPoses = 4;
        t_->mostFlexRecords = std::max(t_->mostFlexRecords, data_.flexRecords.size());
        for (int l = data_.rootLod; l < data_.numLods; ++l) {
            GeometryJob job;
            job.lod = l;
            job.format = completeFormat(kStockSkinnedFormat | vf::userData(4), data_.numBones > 1);
            const LodData& lod = data_.lods[static_cast<size_t>(l)];
            for (uint32_t g = 0; g < lod.groups.size(); ++g) job.groups.push_back(g);
            fake::FakeGeometryService service;
            GeometryOutput output;
            runGeometryJob(data_, job, service, &output);
            const auto* stored = service.find(output.handle);
            if (!output.ok || !stored) continue;
            for (const RangeMorph& morph : stored->desc.morphs) {
                ++t_->rangeMorphs;
                t_->mostRangeTargets = std::max<size_t>(t_->mostRangeTargets, morph.endTarget - morph.firstTarget);
                for (const FlexVertex& vertex : morph.vertices) t_->mostRangeVertices = std::max<size_t>(t_->mostRangeVertices, vertex.vertex + 1u);
            }
            for (int pose = 0; pose < kPoses; ++pose)
                if (!compareRangeMorphs(lod, output.blob, *stored)) return;
        }
    }

    bool compareRangeMorphs(const LodData& lod, const GeometryBlob& blob, const fake::FakeGeometryService::Stored& stored) {
        std::uniform_real_distribution<float> dist(-0.2f, 1.2f);
        std::vector<float> current(static_cast<size_t>(std::max(m_.mdl.header().numFlexDesc, 0))), delayed(current.size());
        for (size_t i = 0; i < current.size(); ++i) {
            current[i] = random_() % 3 ? dist(random_) : 0.0f;
            delayed[i] = random_() % 3 ? dist(random_) : 0.0f;
        }
        const FlexWeights weights{current, delayed};
        const uint16_t* indices = reinterpret_cast<const uint16_t*>(stored.blob.data() + stored.desc.indexOffset);
        for (const BlobGroup& placed : blob.groups) {
            const GroupData& group = lod.groups[placed.group];
            std::vector<MorphDelta> expected(group.vertexCount);
            accumulateFlexes({lod.flexDeltas.data() + group.firstFlexDelta, group.numFlexDeltas}, data_.flexRecords, weights, expected);
            for (uint32_t r = 0; r < placed.numRanges; ++r) {
                const BlobRange& range = blob.ranges[placed.firstRange + r];
                const std::vector<MorphDelta> moved = morphedVertices(stored.desc, placed.group, range.baseVertex, weights);
                for (uint32_t i = 0; i < range.indexCount; ++i) {
                    const uint16_t index = indices[range.firstIndex + i];
                    const MorphDelta& want = expected[range.baseVertex + index - placed.firstVertex];
                    const MorphDelta got = index < moved.size() ? moved[index] : MorphDelta{};
                    const float error = std::max({std::fabs(got.position.x - want.position.x), std::fabs(got.position.y - want.position.y), std::fabs(got.position.z - want.position.z),
                                                  std::fabs(got.normal.x - want.normal.x), std::fabs(got.normal.y - want.normal.y), std::fabs(got.normal.z - want.normal.z),
                                                  std::fabs(got.wrinkle - want.wrinkle)});
                    if (error <= 1e-3f) continue;
                    ++t_->rangeMorphFailures;
                    note("range morph", text("group %u, base vertex %u, index %u: off by %g", placed.group, range.baseVertex, index, error));
                    return false;
                }
            }
        }
        return true;
    }

    // The sums the accumulate pass leaves for the vertices of one range (MorphAccumulate_vs30: the blend of accumulateFlexes).
    std::vector<MorphDelta> morphedVertices(const GeometryDesc& desc, uint32_t group, uint32_t baseVertex, const FlexWeights& weights) const {
        std::vector<MorphDelta> out;
        for (const RangeMorph& morph : desc.morphs) {
            if (morph.group != group || morph.baseVertex != baseVertex) continue;
            std::vector<FlexActivation> targets;
            for (uint32_t target = morph.firstTarget; target < morph.endTarget; ++target) targets.push_back(activateFlex(data_.flexRecords[target], weights));
            for (const FlexVertex& vertex : morph.vertices) {
                if (vertex.vertex >= out.size()) out.resize(vertex.vertex + 1u);
                const FlexActivation& w = targets[vertex.target - morph.firstTarget];
                if (!w.active) continue;
                const float speed = static_cast<float>(vertex.speed) / 255.0f, side = static_cast<float>(vertex.side) / 255.0f;
                const float own = speed * (w.weight - w.delayedWeight) + w.delayedWeight;
                const float pair = speed * (w.pairWeight - w.pairDelayedWeight) + w.pairDelayedWeight;
                const float blended = (pair - own) * side + own;
                MorphDelta& delta = out[vertex.vertex];
                delta.position = {delta.position.x + blended * vertex.position[0], delta.position.y + blended * vertex.position[1], delta.position.z + blended * vertex.position[2]};
                delta.normal = {delta.normal.x + blended * vertex.normal[0], delta.normal.y + blended * vertex.normal[1], delta.normal.z + blended * vertex.normal[2]};
                delta.wrinkle += blended * vertex.wrinkle;
            }
        }
        return out;
    }

    // The triangles of every group, as position triples in draw order.
    static std::vector<float> drawOrder(const LodData& lod, const GroupData& group) {
        std::vector<float> order;
        for (uint32_t r = 0; r < group.numRanges; ++r) {
            const DrawRange& range = lod.ranges[group.firstRange + r];
            for (uint32_t i = 0; i < range.indexCount; ++i) {
                const Vec3& position = lod.vertices[range.baseVertex + lod.indices[range.firstIndex + i]].position;
                order.insert(order.end(), {position.x, position.y, position.z});
            }
        }
        return order;
    }

    // A model that needs several palettes must still draw its triangles in the order of the one-palette build, which is
    // the .vtx's order (alpha-blended meshes depend on it). Also counts what the greedy fit would have saved.
    void checkTriangleOrder() {
        if (data_.numBones < hardwareBones_) return;
        BuildOptions reference;
        reference.hardwareBones = 256;
        ModelData whole;
        std::string error;
        if (!prepareModel(m_.mdl, m_.vvd, m_.vtx, reference, &whole, &error)) {
            ++t_->orderFailures;
            note("order", error);
            return;
        }
        BuildOptions greedyOptions;
        greedyOptions.hardwareBones = hardwareBones_;
        greedyOptions.paletteOrder = PaletteOrder::Greedy;
        ModelData greedy;
        if (prepareModel(m_.mdl, m_.vvd, m_.vtx, greedyOptions, &greedy, &error)) {
            for (int l = data_.rootLod; l < data_.numLods; ++l) t_->greedyRanges += greedy.lods[static_cast<size_t>(l)].ranges.size();
        }
        for (int l = data_.rootLod; l < data_.numLods; ++l) {
            const LodData& lod = data_.lods[static_cast<size_t>(l)];
            const LodData& expected = whole.lods[static_cast<size_t>(l)];
            t_->sequentialRanges += lod.ranges.size();
            if (lod.groups.size() != expected.groups.size()) {
                ++t_->orderFailures;
                note("order", "group count differs from the one-palette build");
                return;
            }
            for (size_t g = 0; g < lod.groups.size(); ++g) {
                if (drawOrder(lod, lod.groups[g]) != drawOrder(expected, expected.groups[g])) {
                    ++t_->orderFailures;
                    note("order", "triangles are drawn in another order than the .vtx lists them");
                    return;
                }
            }
        }
    }

    void checkLodSanity() {
        const auto bounds = [&](const LodData& lod, Vec3* low, Vec3* high) {
            if (lod.vertices.empty()) return false;
            *low = *high = lod.vertices[0].position;
            for (const SourceVertex& v : lod.vertices) {
                low->x = std::min(low->x, v.position.x); low->y = std::min(low->y, v.position.y); low->z = std::min(low->z, v.position.z);
                high->x = std::max(high->x, v.position.x); high->y = std::max(high->y, v.position.y); high->z = std::max(high->z, v.position.z);
            }
            return true;
        };
        Vec3 rootLow, rootHigh;
        if (!bounds(data_.lods[static_cast<size_t>(data_.rootLod)], &rootLow, &rootHigh)) return;
        const float diagonal = std::sqrt((rootHigh.x - rootLow.x) * (rootHigh.x - rootLow.x) + (rootHigh.y - rootLow.y) * (rootHigh.y - rootLow.y) +
                                         (rootHigh.z - rootLow.z) * (rootHigh.z - rootLow.z));
        for (int l = data_.rootLod + 1; l < data_.numLods; ++l) {
            Vec3 low, high;
            if (!bounds(data_.lods[static_cast<size_t>(l)], &low, &high)) continue;
            const float margin = 0.1f * diagonal + 1.0f;
            if (low.x < rootLow.x - margin || low.y < rootLow.y - margin || low.z < rootLow.z - margin ||
                high.x > rootHigh.x + margin || high.y > rootHigh.y + margin || high.z > rootHigh.z + margin) {
                ++t_->lodSanityFailures;
                note("lod sanity", text("LOD %d lies outside LOD %d's bounds", l, data_.rootLod));
                return;
            }
        }
    }

    void checkContentAndSkinning() {
        Oracle oracle(m_.mdl, m_.vvd, m_.vtx);
        const VertexFormat format = completeFormat(kStockSkinnedFormat | vf::userData(4), data_.numBones > 1);
        VertexLayout layout;
        std::string error;
        makeVertexLayout(format, &layout, &error);

        std::vector<Pose> poses;
        for (int p = 0; p < 3; ++p) poses.push_back(randomPose(data_.numBones, random_));

        for (int l = data_.rootLod; l < data_.numLods; ++l) {
            const LodData& lod = data_.lods[static_cast<size_t>(l)];
            const std::vector<SourceGroup> expected = oracle.lod(l);
            if (expected.size() != lod.groups.size()) {
                ++t_->contentFailures;
                note("content", text("LOD %d: %zu groups, expected %zu", l, lod.groups.size(), expected.size()));
                return;
            }
            std::vector<uint32_t> all(lod.groups.size());
            for (uint32_t g = 0; g < all.size(); ++g) all[g] = g;
            GeometryBlob blob;
            if (!packGeometry(lod, all, layout, &blob)) {
                ++t_->contentFailures;
                note("content", "pack refused");
                return;
            }
            const BlobReader reader(blob, data_);
            if (!compareGroups(l, expected, reader, poses)) return;
        }
        t_->stockStrips += oracle.stockStrips;
        t_->tristrips += oracle.tristrips;
    }

    bool compareGroups(int lodIndex, const std::vector<SourceGroup>& expected, const BlobReader& reader, const std::vector<Pose>& poses) {
        for (size_t g = 0; g < expected.size(); ++g) {
            const BlobGroup& placed = reader.blob().groups[g];
            for (const Pose& pose : poses) {
                std::vector<DecodedTriangle> got = reader.triangles(placed, pose);
                struct Reference {
                    uint64_t key;
                    Skinned corner[3];
                };
                std::vector<Reference> want;
                want.reserve(expected[g].triangles.size());
                for (const SourceTriangle& triangle : expected[g].triangles) {
                    Reference reference;
                    reference.key = triangleKey(triangle.corner[0].vertex, triangle.corner[1].vertex, triangle.corner[2].vertex);
                    for (int c = 0; c < 3; ++c) {
                        const SourceVertex& v = triangle.corner[c].vertex;
                        reference.corner[c] = skin(pose, v, v.numBones, [&](int k) { return static_cast<size_t>(v.bone[k]); }, v.weight);
                    }
                    want.push_back(reference);
                }
                if (got.size() != want.size()) {
                    ++t_->contentFailures;
                    note("content", text("LOD %d group %zu: %zu triangles, expected %zu", lodIndex, g, got.size(), want.size()));
                    return false;
                }
                const auto order = [](const auto& a, const auto& b) {
                    if (a.key != b.key) return a.key < b.key;
                    return std::memcmp(&a.corner[0].position, &b.corner[0].position, sizeof(Vec3)) < 0;
                };
                std::sort(got.begin(), got.end(), order);
                std::sort(want.begin(), want.end(), order);
                for (size_t i = 0; i < got.size(); ++i) {
                    if (got[i].key != want[i].key) {
                        ++t_->contentFailures;
                        note("content", text("LOD %d group %zu: triangle %zu differs", lodIndex, g, i));
                        return false;
                    }
                    for (int c = 0; c < 3; ++c) {
                        const float error = std::max({std::fabs(got[i].corner[c].position.x - want[i].corner[c].position.x),
                                                      std::fabs(got[i].corner[c].position.y - want[i].corner[c].position.y),
                                                      std::fabs(got[i].corner[c].position.z - want[i].corner[c].position.z)});
                        t_->worstSkinError = std::max<double>(t_->worstSkinError, error);
                        const Vec3& wanted = want[i].corner[c].position;
                        const float tolerance = 2e-5f * (64.0f + std::max({std::fabs(wanted.x), std::fabs(wanted.y), std::fabs(wanted.z)}));
                        if (!near(got[i].corner[c].position, wanted, tolerance) ||
                            !near(got[i].corner[c].normal, want[i].corner[c].normal, 1e-3f)) {
                            ++t_->skinFailures;
                            note("skinning", text("LOD %d group %zu triangle %zu corner %d: error %g", lodIndex, g, i, c, error));
                            return false;
                        }
                    }
                }
            }
        }
        return true;
    }

    // The compressed layout of the same data must decode to the uncompressed one.
    void checkCompression() {
        const bool skinned = data_.numBones > 1;
        VertexLayout plain, packed;
        makeVertexLayout(completeFormat(kStockSkinnedFormat | vf::userData(4), skinned), &plain, nullptr);
        makeVertexLayout(completeFormat(kStockSkinnedFormat | vf::userData(4) | vf::kCompressed, skinned), &packed, nullptr);
        const LodData& lod = data_.lods[static_cast<size_t>(data_.rootLod)];
        std::vector<uint32_t> all(lod.groups.size());
        for (uint32_t g = 0; g < all.size(); ++g) all[g] = g;
        GeometryBlob a, b;
        if (!packGeometry(lod, all, plain, &a) || !packGeometry(lod, all, packed, &b)) return;
        for (uint32_t v = 0; v < a.vertexCount; ++v) {
            const SourceVertex x = unpackVertex(plain, a.bytes.data() + size_t{v} * plain.stride);
            const SourceVertex y = unpackVertex(packed, b.bytes.data() + size_t{v} * packed.stride);
            const float dot = x.normal.x * y.normal.x + x.normal.y * y.normal.y + x.normal.z * y.normal.z;
            const float length = x.normal.x * x.normal.x + x.normal.y * x.normal.y + x.normal.z * x.normal.z;
            const float angle = length < 0.25f ? 0.0f : std::acos(std::clamp(dot, -1.0f, 1.0f)) * 57.29578f;
            t_->worstNormalAngle = std::max<double>(t_->worstNormalAngle, angle);
            bool ok = std::memcmp(&x.position, &y.position, sizeof(Vec3)) == 0 && x.u == y.u && x.v == y.v && angle < kMaxQuantisedNormalAngle;
            if (skinned) {
                ok = ok && std::memcmp(x.bone, y.bone, sizeof(x.bone)) == 0 && std::fabs(x.weight[0] - y.weight[0]) < 1e-3f && std::fabs(x.weight[1] - y.weight[1]) < 1e-3f;
            }
            if (!ok) {
                ++t_->compressionFailures;
                note("compression", text("vertex %u differs (normal angle %.2f)", v, angle));
                return;
            }
        }
    }


    // What the engine reads to light a static prop (engine.dll 10EFE0): per group of every LOD from the root, the .vtx's
    // origMeshVertId of each vertex plus 4 copies of the last, and colour mesh numbers that count up over LODs, meshes and groups.
    bool checkStaticPropTree(const StudioHardwareData& hardware, std::string* problem) {
        int32_t expectedColorMesh = 0;
        for (int l = hardware.rootLod; l < hardware.numLods; ++l) {
            const StudioLodData& lod = hardware.lods[l];
            int flatMesh = 0;
            for (int b = 0; b < m_.mdl.header().numBodyParts; ++b) {
                const MdlBodyPart* bodyPart = m_.mdl.bodyPart(b);
                const VtxBodyPart* vtxBodyPart = m_.vtx.bodyPart(b);
                for (int m = 0; bodyPart && vtxBodyPart && m < bodyPart->numModels; ++m) {
                    const MdlModel* model = m_.mdl.model(*bodyPart, m);
                    const VtxModel* vtxModel = m_.vtx.model(*vtxBodyPart, m);
                    const VtxModelLod* vtxLod = vtxModel ? m_.vtx.lod(*vtxModel, l) : nullptr;
                    for (int k = 0; model && k < model->numMeshes; ++k, ++flatMesh) {
                        if (flatMesh >= hardware.numStudioMeshes) return *problem = "more meshes than the tree", false;
                        const StudioMeshData& mesh = lod.meshData[flatMesh];
                        const VtxMesh* vtxMesh = vtxLod ? m_.vtx.mesh(*vtxLod, k) : nullptr;
                        // A refused group (weights that do not sum to one) has no entry; compare only when every .vtx group has one.
                        const bool complete = vtxMesh && vtxMesh->numStripGroups == mesh.numGroups;
                        for (int g = 0; g < mesh.numGroups; ++g) {
                            const StudioMeshGroup& group = mesh.groups[g];
                            if (group.colorMeshId != expectedColorMesh++) return *problem = "colour mesh numbering", false;
                            if (group.numVertices == 0) continue;
                            if (!group.groupIndexToMeshIndex) return *problem = "group vertex map missing", false;
                            if (!complete) continue;
                            const VtxStripGroup* vtxGroup = m_.vtx.stripGroup(*vtxMesh, g);
                            const VtxVertex* vertices = vtxGroup ? m_.vtx.vertices(*vtxGroup) : nullptr;
                            if (!vertices || vtxGroup->numVerts != group.numVertices) return *problem = "group vertex count", false;
                            for (int v = 0; v < group.numVertices; ++v)
                                if (group.groupIndexToMeshIndex[v] != vertices[v].origMeshVertId) return *problem = "group vertex map", false;
                            for (uint32_t p = 0; p < kMeshVertexMapPadding; ++p)
                                if (group.groupIndexToMeshIndex[group.numVertices + p] != vertices[group.numVertices - 1].origMeshVertId)
                                    return *problem = "group vertex map padding", false;
                        }
                    }
                }
            }
        }
        return true;
    }
    void checkPublish() {
        fake::FakeGeometryService geometry;
        fake::FakeMaterialSource materials;
        StudioHardwareData hardware{};
        FinishResult result;
        std::string error;
        const auto start = std::chrono::steady_clock::now();
        ModelData copy = data_;
        const bool ok = finishModel(m_.mdl, std::move(copy), materials, geometry, &hardware, &result, &error);
        t_->finishSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (!ok) {
            ++t_->publishFailures;
            note("publish", error);
            return;
        }
        t_->geometries += result.geometries;
        t_->vertexBytes += result.vertexBytes;
        t_->indexBytes += result.indexBytes;

        std::string problem;
        if (!checkStaticPropTree(hardware, &problem)) {
        } else if (hardware.rootLod != data_.rootLod || hardware.numLods != data_.numLods || hardware.numStudioMeshes != data_.numMeshes) problem = "hardware data header";
        else if (!result.resident || geometry.live() != result.geometries) problem = "geometry count or residency";
        else if (materials.held != test::materialHoldsOf(hardware)) problem = "material references";
        else {
            for (int l = 0; l < hardware.numLods && problem.empty(); ++l) {
                const StudioLodData& lod = hardware.lods[l];
                if (lod.switchPoint != data_.lods[static_cast<size_t>(l)].switchPoint || lod.numMaterials != m_.mdl.header().numTextures) problem = "LOD switch point or materials";
                if (l < hardware.rootLod) continue;
                const LodGeometry& built = hardwareModelOf(&hardware)->lodGeometry[static_cast<size_t>(l)];
                if (!lod.meshData && hardware.numStudioMeshes > 0) { problem = "stock mesh tree missing"; break; }
                // The engine's walk (110540): every mesh, every group, numVertices of the .vtx group.
                uint64_t treeVertices = 0, sourceVertices = 0;
                for (int m = 0; m < hardware.numStudioMeshes; ++m)
                    for (int g = 0; g < lod.meshData[m].numGroups; ++g) treeVertices += static_cast<uint32_t>(lod.meshData[m].groups[g].numVertices);
                for (const GroupData& group : data_.lods[static_cast<size_t>(l)].groups) sourceVertices += group.sourceVertexCount;
                if (treeVertices != sourceVertices) problem = "stock mesh tree vertex count";
                if (built.groups.size() != data_.lods[static_cast<size_t>(l)].groups.size() || built.meshes.size() != static_cast<size_t>(data_.numMeshes)) problem = "group table";
                const LodData& source = data_.lods[static_cast<size_t>(l)];
                if (built.flexDeltas.size() != source.flexDeltas.size() || built.meshVertexMap != source.meshVertexMap || built.decalBoneRemap != source.decalBoneRemap)
                    problem = "flex deltas, vertex map or decal bones";
                for (const HwGroup& group : built.groups) {
                    const GeometryHandle handle = built.geometries[group.geometry];
                    const fake::FakeGeometryService::Stored* stored = geometry.find(handle);
                    if (!stored || group.firstRange + group.numRanges > built.ranges.size()) { problem = "group geometry"; break; }
                    for (uint32_t r = 0; r < group.numRanges; ++r) {
                        const HwRange& range = built.ranges[group.firstRange + r];
                        if (range.baseVertex >= stored->desc.vertexCount && range.indexCount) problem = "range base vertex";
                        if (range.firstIndex + range.indexCount > stored->desc.indexCount) problem = "range indices";
                    }
                }
            }
        }
        unloadModel(&hardware);
        if (problem.empty() && (geometry.live() != 0 || geometry.badReleases != 0 || hardware.lods != nullptr)) problem = "unload left geometry";
        if (problem.empty() && (materials.held != 0 || materials.badReleases != 0)) problem = "unload left material references";
        if (!problem.empty()) {
            ++t_->publishFailures;
            note("publish", problem);
        }
    }

    ModelUnderTest& m_;
    int hardwareBones_;
    std::mt19937 random_;
    Totals* t_;
    ModelData data_;
};

// ---------------------------------------------------------------------------------------------------------------

Totals runPass(const PackLibrary& library, const std::vector<std::string>& paths, int hardwareBones, unsigned threads) {
    Totals total;
    std::mutex mutex;
    std::atomic<size_t> next{0};
    std::vector<std::thread> workers;
    for (unsigned w = 0; w < threads; ++w) {
        workers.emplace_back([&] {
            Totals local;
            for (size_t i = next++; i < paths.size(); i = next++) {
                ModelUnderTest model;
                model.path = paths[i];
                if (!library.loadModel(paths[i], model.files) || model.files.vtx.empty() || model.files.vvd.empty()) continue;
                std::string error;
                if (!model.mdl.open(model.files.mdl.data(), model.files.mdl.size(), &error) || !model.vvd.open(model.files.vvd.data(), model.files.vvd.size(), &error) ||
                    !model.vtx.open(model.files.vtx.data(), model.files.vtx.size(), model.mdl, &error))
                    continue;
                ModelTest(model, hardwareBones, static_cast<unsigned>(i) * 2654435761u + 1, &local).run();
            }
            std::lock_guard<std::mutex> lock(mutex);
            total.add(local);
        });
    }
    for (std::thread& worker : workers) worker.join();
    return total;
}

}   // namespace

// ---------------------------------------------------------------------------------------------------------------
// The long layout of strip groups and strips, which no model of the game's packs has

// The file with every strip group and strip rewritten eight bytes longer, behind the old ones, each group's data behind its strips.
std::vector<uint8_t> withLongGroups(std::vector<uint8_t> file) {
    const auto append = [&file](size_t bytes) {
        const size_t at = file.size();
        file.resize(at + bytes);
        return at;
    };
    const auto read = [&file]<class T>(size_t at, T* value) { std::memcpy(value, file.data() + at, sizeof(T)); };
    const auto write = [&file]<class T>(size_t at, const T& value) { std::memcpy(file.data() + at, &value, sizeof(T)); };
    const auto distance = [](size_t from, size_t to) { return static_cast<int32_t>(static_cast<int64_t>(to) - static_cast<int64_t>(from)); };
    VtxHeader header;
    read(0, &header);
    for (int b = 0; b < header.numBodyParts; ++b) {
        const size_t partAt = static_cast<size_t>(header.bodyPartOffset) + b * sizeof(VtxBodyPart);
        VtxBodyPart part;
        read(partAt, &part);
        for (int m = 0; m < part.numModels; ++m) {
            const size_t modelAt = partAt + part.modelOffset + m * sizeof(VtxModel);
            VtxModel model;
            read(modelAt, &model);
            for (int l = 0; l < model.numLods; ++l) {
                const size_t lodAt = modelAt + model.lodOffset + l * sizeof(VtxModelLod);
                VtxModelLod lod;
                read(lodAt, &lod);
                for (int k = 0; k < lod.numMeshes; ++k) {
                    const size_t meshAt = lodAt + lod.meshOffset + k * sizeof(VtxMesh);
                    VtxMesh mesh;
                    read(meshAt, &mesh);
                    const size_t oldGroups = meshAt + mesh.stripGroupOffset, groups = append((sizeof(VtxStripGroup) + kVtxTopologyBytes) * mesh.numStripGroups);
                    mesh.stripGroupOffset = distance(meshAt, groups);
                    write(meshAt, mesh);
                    for (int g = 0; g < mesh.numStripGroups; ++g) {
                        const size_t oldAt = oldGroups + g * sizeof(VtxStripGroup), groupAt = groups + g * (sizeof(VtxStripGroup) + kVtxTopologyBytes);
                        VtxStripGroup group;
                        read(oldAt, &group);
                        const size_t oldStrips = oldAt + group.stripOffset, strips = append((sizeof(VtxStrip) + kVtxTopologyBytes) * group.numStrips);
                        for (int s = 0; s < group.numStrips; ++s) {
                            const size_t oldStrip = oldStrips + s * sizeof(VtxStrip), stripAt = strips + s * (sizeof(VtxStrip) + kVtxTopologyBytes);
                            VtxStrip strip;
                            read(oldStrip, &strip);
                            strip.boneStateChangeOffset += distance(stripAt, oldStrip);
                            write(stripAt, strip);
                        }
                        const auto move = [&](int32_t* offset, size_t bytes) {
                            const size_t to = append(bytes);
                            std::memcpy(file.data() + to, file.data() + oldAt + *offset, bytes);
                            *offset = distance(groupAt, to);
                        };
                        move(&group.vertOffset, sizeof(VtxVertex) * group.numVerts);
                        move(&group.indexOffset, sizeof(VtxIndex) * group.numIndices);
                        group.stripOffset = distance(groupAt, strips);
                        write(groupAt, group);
                    }
                }
            }
        }
    }
    return file;
}

template <class T>
bool sameBytes(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
}

int testLayouts(const PackLibrary& library) {
    int failures = 0;
    const auto check = [&failures](bool ok, const std::string& what) {
        printf("  %s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
        failures += !ok;
    };
    printf("both layouts of a .vtx\n");
    int withSeveral = 0;
    for (const char* name : {"models/humans/group01/male_01.mdl", "models/humans/group01/female_01.mdl", "models/kleiner.mdl"}) {
        ModelFiles files;
        if (!library.loadModel(name, files) || files.vtx.empty()) {
            check(false, std::string(name) + " is there");
            continue;
        }
        BuildOptions options;
        options.keepDecalGeometry = true;
        std::string error;
        const auto build = [&](const std::vector<uint8_t>& vtxFile, VtxView* vtx, ModelData* data) {
            MdlView mdl;
            VvdView vvd;
            return mdl.open(files.mdl.data(), files.mdl.size(), &error) && vvd.open(files.vvd.data(), files.vvd.size(), &error) &&
                   vtx->open(vtxFile.data(), vtxFile.size(), mdl, &error) && prepareModel(mdl, vvd, *vtx, options, data, &error);
        };
        VtxView vtx, later, longer, cut;
        ModelData data, laterData, longData, cutData;
        const bool built = build(files.vtx, &vtx, &data);
        reinterpret_cast<MdlHeader*>(files.mdl.data())->version = kLastShortVtxVersion + 1;
        check(built && build(files.vtx, &later, &laterData) && later.shortLayout(), std::string(name) + ": a later model with the short layout is read as that");
        std::vector<uint8_t> longFile = withLongGroups(files.vtx);
        const bool longBuilt = build(longFile, &longer, &longData);
        bool same = longBuilt && longData.lods.size() == data.lods.size();
        size_t strips = 0;
        for (size_t l = 0; same && l < data.lods.size(); ++l) {
            const LodData &a = data.lods[l], &b = longData.lods[l];
            same = sameBytes(a.vertices, b.vertices) && sameBytes(a.indices, b.indices) && sameBytes(a.ranges, b.ranges) && sameBytes(a.decalIndices, b.decalIndices);
            strips += a.ranges.size();
        }
        check(same && !longer.shortLayout() && longer.extent() == longFile.size(),
              std::string(name) + ": the long layout builds the same model, " + std::to_string(strips) + " ranges " + error);
        // Every length of the file, some of them: refused or built, never read past its end (the last page after it is not there).
        for (size_t part = 1; part < 16; ++part) {
            const size_t size = longFile.size() * part / 16, whole = (size + 0xFFFF) & ~size_t{0xFFFF};
            auto* pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, whole + 0x10000, MEM_RESERVE, PAGE_NOACCESS));
            VirtualAlloc(pages, whole, MEM_COMMIT, PAGE_READWRITE);
            uint8_t* end = pages + whole;
            const uint8_t* start = static_cast<uint8_t*>(std::memcpy(end - (size & ~size_t{15}), longFile.data(), size & ~size_t{15}));
            MdlView mdl;
            VvdView vvd;
            mdl.open(files.mdl.data(), files.mdl.size(), &error);
            vvd.open(files.vvd.data(), files.vvd.size(), &error);
            if (cut.open(start, size & ~size_t{15}, mdl, &error)) prepareModel(mdl, vvd, cut, options, &cutData, &error);
            VirtualFree(pages, 0, MEM_RELEASE);
        }
        // The game looks for tristrips with the short stride in the long layout too, and drops the group when it finds one.
        const VtxStripGroup* several = nullptr;
        const VtxModelLod* first = longer.lod(*longer.model(*longer.bodyPart(0), 0), 0);
        for (int k = 0; k < first->numMeshes && !several; ++k) {
            const VtxMesh* mesh = longer.mesh(*first, k);
            for (int g = 0; g < mesh->numStripGroups && !several; ++g)
                if (const VtxStripGroup* group = longer.stripGroup(*mesh, g); group->numStrips > 1) several = group;
        }
        if (!several) continue;
        ++withSeveral;
        const int before = longer.stripCount(*several);
        const size_t flagsOfSecond = static_cast<size_t>(reinterpret_cast<const uint8_t*>(longer.strip(*several, 0)) - longFile.data()) + sizeof(VtxStrip) + offsetof(VtxStrip, flags);
        longFile[flagsOfSecond] = kStripTriStrip;
        check(before == several->numStrips && longer.stripCount(*several) == 0, std::string(name) + ": a tristrip flag where the short stride finds it drops the group");
    }
    check(withSeveral > 0, "a model has a group of several strips");
    return failures;
}

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    size_t maxModels = 0;
    unsigned threads = 8;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--game" && i + 1 < argc) gameDirectory = argv[++i];
        else if (argument == "--models" && i + 1 < argc) maxModels = static_cast<size_t>(atoll(argv[++i]));
        else if (argument == "--threads" && i + 1 < argc) threads = static_cast<unsigned>(atoi(argv[++i]));
        else { printf("usage: modeltest [--game <folder>] [--models <n>] [--threads <n>]\n"); return 2; }
    }

    PackLibrary library;
    const size_t mounted = library.mount(defaultPacks(gameDirectory));
    std::vector<std::string> paths = library.modelPaths();
    if (maxModels && paths.size() > maxModels) paths.resize(maxModels);
    printf("%zu packs, %zu models listed\n", mounted, paths.size());
    if (mounted == 0 || paths.empty()) {
        printf("FAIL no packs or models: the game is not installed here\n");
        return 1;
    }

    int failures = testLayouts(library);
    for (const int hardwareBones : {kStockHardwareBones, 12}) {
        const auto start = std::chrono::steady_clock::now();
        const Totals t = runPass(library, paths, hardwareBones, threads);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        printf("palette size %d: %zu models, %.1f s wall\n", hardwareBones, t.models, seconds);
        printf("  %llu groups, %llu draw ranges (the .vtx has %llu strips), %llu triangles\n", static_cast<unsigned long long>(t.groups), static_cast<unsigned long long>(t.ranges),
               static_cast<unsigned long long>(t.stockStrips), static_cast<unsigned long long>(t.triangles));
        printf("  vertices %llu source -> %llu built (%.3fx), %zu geometries, %.1f MB vertex data, %.1f MB index data\n", static_cast<unsigned long long>(t.sourceVertices),
               static_cast<unsigned long long>(t.builtVertices), t.sourceVertices ? static_cast<double>(t.builtVertices) / static_cast<double>(t.sourceVertices) : 0.0, t.geometries,
               static_cast<double>(t.vertexBytes) / 1048576.0, static_cast<double>(t.indexBytes) / 1048576.0);
        printf("  %zu models with more bones than a palette holds, %zu palettes, at most %zu in a model; %zu tristrips, %zu odd weight sums, %zu mesh ids out of file order\n",
               t.modelsWithPalettes, t.palettes, t.maxPalettes, t.tristrips, t.weightSumOdd, t.meshIdMismatches);
        printf("  build %.3f ms per model (single thread), publish %.3f ms; worst skin error %.2e, worst compressed normal %.2f deg\n",
               t.models ? 1000.0 * t.buildSeconds / static_cast<double>(t.models) : 0.0, t.models ? 1000.0 * t.finishSeconds / static_cast<double>(t.models) : 0.0, t.worstSkinError,
               t.worstNormalAngle);
        printf("  %zu flexed models (%zu with converted flex data), %llu flex deltas; %zu models whose LOD 1 leaves LOD 0's bounds\n", t.flexModels, t.flexConvertedModels,
               static_cast<unsigned long long>(t.flexDeltas), t.lodSanityFailures);
        printf("  %llu draw ranges differ from the one before in the model matrix only\n", static_cast<unsigned long long>(t.joinedRanges));
        if (t.sequentialRanges)
            printf("  triangle order kept across palettes: %llu draw ranges in order, %llu if triangles could move between palettes\n", static_cast<unsigned long long>(t.sequentialRanges),
                   static_cast<unsigned long long>(t.greedyRanges));
        printf("  %zu models with eyeballs (%zu eyeballs drawn by no mesh), %llu decal vertices kept, %zu models with a hardware-morph decal bone remap (%zu over the slot count)\n", t.eyeModels,
               t.eyesWithoutMesh, static_cast<unsigned long long>(t.decalVertices), t.remapModels, t.remapOverflows);
        for (const std::string& line : t.lines) printf("  %s\n", line.c_str());

        const auto check = [&](bool ok, const char* what, size_t count) {
            if (!ok) {
                ++failures;
                printf("  FAIL %s: %zu\n", what, count);
            }
        };
        check(t.models > 0, "models tested", t.models);
        check(t.buildFailures == 0, "every model builds", t.buildFailures);
        check(t.structureFailures == 0, "ranges, indices and palette slots lie inside what they refer to", t.structureFailures);
        check(t.contentFailures == 0, "merged buffers equal the source meshes", t.contentFailures);
        check(t.skinFailures == 0, "re-striped skinning equals CPU skinning", t.skinFailures);
        check(t.compressionFailures == 0, "compressed vertices decode to the uncompressed ones", t.compressionFailures);
        check(t.publishFailures == 0, "hardware data publishes and unloads cleanly", t.publishFailures);
        check(t.flexFailures == 0, "flex deltas lie on their group's vertices and are sane", t.flexFailures);
        check(t.lodSanityFailures <= t.models / 1000, "lower LODs lie around the root LOD (a few authored LOD models differ)", t.lodSanityFailures);
        printf("  flex weight stage: %llu active flexes over random poses\n", static_cast<unsigned long long>(t.activeFlexes));
        check(t.flexSumFailures == 0, "flex accumulation equals a second reading of the .mdl", t.flexSumFailures);
        printf("  range morphs: %zu over all LODs; at most %zu flex records in a model, %zu flexes and %zu vertices in a range\n", t.rangeMorphs, t.mostFlexRecords, t.mostRangeTargets,
               t.mostRangeVertices);
        check(t.rangeMorphFailures == 0, "the morph of every range moves its vertices as the CPU flex does, on every LOD", t.rangeMorphFailures);
        check(t.extraFailures == 0, "eyes, decal runs and the decal bone remap are consistent", t.extraFailures);
        check(t.orderFailures == 0, "triangles keep the .vtx order across palettes", t.orderFailures);
        check(t.tristrips == 0, "no tristrips in the corpus", t.tristrips);
    }
    printf("%s\n", failures ? "FAILED" : "all checks hold");
    return failures ? 1 : 0;
}
