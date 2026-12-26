#include "decal_triangles.h"
#include "vertex_source.h"
#include "model_data.h"
#include "model_restrip.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <map>

namespace sr {

namespace {

constexpr uint32_t kVvdVertexBytes = sizeof(VvdVertex);
constexpr int kBoneIdLimit = 256;

std::string format(const char* text, ...) {
    char buffer[256];
    va_list arguments;
    va_start(arguments, text);
    vsnprintf(buffer, sizeof(buffer), text, arguments);
    va_end(arguments);
    return buffer;
}

// One vertex-animation record of a mesh, before it is attached to the output vertices that use the mesh vertex.
struct FlexEntry {
    uint32_t meshVertex;
    uint16_t flexDesc;
    uint16_t record;
    uint8_t speed, side;
    Vec3 position, normal;
    float wrinkle;
};

class ModelBuilder {
public:
    ModelBuilder(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, const BuildOptions& options, ModelData* out)
        : mdl_(mdl), vvd_(vvd), vtx_(vtx), out_(out), hardwareBones_(std::clamp(options.hardwareBones, kMinHardwareBones, kBoneIdLimit)),
          paletteOrder_(options.paletteOrder), keepDecalGeometry_(options.keepDecalGeometry) {}

    bool run(std::string* error) {
        error_ = error;
        const MdlHeader& header = mdl_.header();
        if (header.numTextures < 0 || header.numSkinRef < 0) return fail(format("%d textures, %d skin slots", header.numTextures, header.numSkinRef));
        if (vvd_.header().checksum != header.checksum || vtx_.header().checksum != header.checksum) return fail("the three files do not share a checksum");
        if (header.numBones < 1 || header.numBones > kBoneIdLimit) return fail(format("%d bones", header.numBones));
        if (!source_.open(vvd_, error)) return false;

        const int numLods = vtx_.header().numLods;
        *out_ = ModelData();
        out_->name = mdl_.name();
        out_->numBones = header.numBones;
        out_->bonePoses = readBonePoses(mdl_);
        out_->numLods = numLods;
        out_->rootLod = std::min<int>(header.rootLod, numLods - 1);
        out_->hardwareBones = hardwareBones_;
        out_->lods.resize(static_cast<size_t>(numLods));
        rigid_ = header.numBones == 1;
        flexScale_ = (header.flags & kStudioVertAnimFixedPointScale) ? header.vertAnimFixedPointScale : kDefaultVertAnimScale;
        flexConverted_ = (header.flags & kStudioFlexesConverted) != 0;

        // Stock takes every LOD's switch point from the first model of the first body part.
        const VtxBodyPart* firstBodyPart = vtx_.bodyPart(0);
        const VtxModel* firstModel = firstBodyPart ? vtx_.model(*firstBodyPart, 0) : nullptr;
        for (int lod = 0; lod < numLods; ++lod) {
            const VtxModelLod* entry = firstModel ? vtx_.lod(*firstModel, lod) : nullptr;
            out_->lods[static_cast<size_t>(lod)].switchPoint = entry ? entry->switchPoint : 0.0f;
        }

        if (!collectFlexes() || !collectEyes() || !collectBodyTable()) return false;
        for (int lod = out_->rootLod; lod < numLods; ++lod)
            if (!buildLod(lod)) return false;
        measureBoneReach();
        return true;
    }

    void measureBoneReach() {
        out_->boneReach.assign(static_cast<size_t>(out_->numBones), -1.0f);
        out_->boneFlexReach.assign(static_cast<size_t>(out_->numBones), 0.0f);
        const auto length = [](float x, float y, float z) { return std::sqrt(x * x + y * y + z * z); };
        std::vector<float> flexed;      // per vertex, every flex of it pulling the same way
        for (size_t level = 0; level < out_->lods.size(); ++level) {
            const LodData& lod = out_->lods[level];
            const uint32_t usedByLevel = kBoneUsedByVertexLod0 << level;
            flexed.assign(lod.vertices.size(), 0.0f);
            for (const GroupData& group : lod.groups)
                for (uint32_t d = group.firstFlexDelta; d < group.firstFlexDelta + group.numFlexDeltas; ++d) {
                    const FlexDelta& delta = lod.flexDeltas[d];
                    flexed[group.firstVertex + delta.vertex] += length(delta.position.x, delta.position.y, delta.position.z) * std::fabs(out_->flexRecords[delta.record].scale);
                }
            for (const DrawRange& range : lod.ranges) {
                const std::vector<uint16_t>* palette = range.palette == kNoPalette ? nullptr : &out_->palettes[range.palette].bones;
                for (uint32_t i = range.firstIndex; i < range.firstIndex + range.indexCount; ++i) {
                    const size_t at = range.baseVertex + lod.indices[i];
                    const SourceVertex& vertex = lod.vertices[at];
                    for (int k = 0; k < vertex.numBones; ++k) {
                        const size_t bone = palette && !out_->bonePoses.empty() ? (*palette)[vertex.bone[k]] : 0;
                        if (bone >= out_->boneReach.size()) continue;
                        const Vec3& p = vertex.position;
                        float x = p.x, y = p.y, z = p.z;
                        // as computePoseToWorld: a bone the LOD does not claim is drawn with the matrix as it came
                        if (bone < out_->bonePoses.size() && (out_->bonePoses[bone].flags & usedByLevel)) {
                            const auto& m = out_->bonePoses[bone].poseToBone.m;
                            x = m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3];
                            y = m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3];
                            z = m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z + m[2][3];
                        }
                        if (out_->meshHigh.x < out_->meshLow.x) out_->meshLow = out_->meshHigh = {x, y, z};
                        out_->meshLow = {std::min(out_->meshLow.x, x), std::min(out_->meshLow.y, y), std::min(out_->meshLow.z, z)};
                        out_->meshHigh = {std::max(out_->meshHigh.x, x), std::max(out_->meshHigh.y, y), std::max(out_->meshHigh.z, z)};
                        out_->boneReach[bone] = std::max(out_->boneReach[bone], length(x, y, z));
                        out_->boneFlexReach[bone] = std::max(out_->boneFlexReach[bone], flexed[at]);
                    }
                }
            }
        }
    }

private:
    bool fail(const std::string& reason) {
        *error_ = reason;
        return false;
    }

    // Meshes are numbered in file order, which is the order the engine's mesh ids follow.
    template <class Visit>
    bool forEachMesh(Visit&& visit) {
        int meshId = 0;
        for (int b = 0; b < mdl_.header().numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = mdl_.bodyPart(b);
            if (!bodyPart) return fail(format("body part %d does not fit", b));
            for (int m = 0; m < bodyPart->numModels; ++m) {
                const MdlModel* model = mdl_.model(*bodyPart, m);
                if (!model) return fail(format("model %d/%d does not fit", b, m));
                for (int k = 0; k < model->numMeshes; ++k) {
                    const MdlMesh* mesh = mdl_.mesh(*model, k);
                    if (!mesh) return fail(format("mesh %d/%d/%d does not fit", b, m, k));
                    if (!visit(b, m, k, *model, *mesh, meshId++)) return false;
                }
            }
        }
        return true;
    }

    bool collectFlexes() {
        out_->numMeshes = 0;
        flexByMesh_.clear();
        const bool ok = forEachMesh([&](int, int, int, const MdlModel&, const MdlMesh& mesh, int meshId) {
            out_->numMeshes = meshId + 1;
            flexByMesh_.emplace_back();
            return mesh.numFlexes == 0 || readFlexes(mesh, &flexByMesh_.back());
        });
        return ok;
    }

    bool collectBodyTable() {
        const MdlHeader& header = mdl_.header();
        BodyTable& table = out_->body;
        uint32_t nextMesh = 0;
        for (int b = 0; b < header.numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = mdl_.bodyPart(b);
            if (!bodyPart) return fail(format("body part %d does not fit", b));
            table.bodyParts.push_back({bodyPart->base, bodyPart->numModels, static_cast<uint32_t>(table.models.size())});
            for (int m = 0; m < bodyPart->numModels; ++m) {
                const MdlModel* model = mdl_.model(*bodyPart, m);
                if (!model) return fail(format("model %d/%d does not fit", b, m));
                table.models.push_back({nextMesh, static_cast<uint32_t>(model->numMeshes)});
                nextMesh += static_cast<uint32_t>(model->numMeshes);
            }
        }
        table.numSkinRef = header.numSkinRef;
        table.numSkinFamilies = header.numSkinFamilies;
        for (int family = 0; family < header.numSkinFamilies; ++family) {
            const int16_t* row = mdl_.skinFamily(family);
            if (!row && header.numSkinRef > 0) return fail(format("skin family %d does not fit", family));
            table.skinRef.insert(table.skinRef.end(), row, row + header.numSkinRef);
        }
        return true;
    }

    bool collectEyes() {
        const MdlHeader& header = mdl_.header();
        for (int b = 0; b < header.numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = mdl_.bodyPart(b);
            if (!bodyPart) return fail(format("body part %d does not fit", b));
            for (int m = 0; m < bodyPart->numModels; ++m) {
                const MdlModel* model = mdl_.model(*bodyPart, m);
                if (!model) return fail(format("model %d/%d does not fit", b, m));
                for (int e = 0; e < model->numEyeballs; ++e) {
                    const MdlEyeball* eyeball = mdl_.eyeball(*model, e);
                    if (!eyeball) return fail(format("eyeball %d/%d/%d does not fit", b, m, e));
                    EyeData eye;
                    eye.bodyPart = b;
                    eye.model = m;
                    eye.index = e;
                    eye.record = *eyeball;
                    out_->eyes.push_back(eye);
                }
            }
        }
        return forEachMesh([&](int b, int m, int, const MdlModel&, const MdlMesh& mesh, int meshId) {
            if (mesh.materialType != kMeshMaterialEyes) return true;
            for (EyeData& eye : out_->eyes)
                if (eye.bodyPart == b && eye.model == m && eye.index == mesh.materialParam) eye.meshId = meshId;
            return true;
        });
    }

    int32_t eyeOfMesh(int meshId) const {
        for (size_t i = 0; i < out_->eyes.size(); ++i)
            if (out_->eyes[i].meshId == meshId) return static_cast<int32_t>(i);
        return -1;
    }

    bool readFlexes(const MdlMesh& mesh, std::vector<FlexEntry>* entries) {
        const ByteView& bytes = mdl_.bytes();
        for (int f = 0; f < mesh.numFlexes; ++f) {
            const MdlFlex* flex = mdl_.flex(mesh, f);
            if (!flex) return fail("a flex does not fit");
            const bool wrinkle = flex->vertAnimType == kVertAnimWrinkleType;
            FlexRecord record;
            record.flexDesc = static_cast<uint16_t>(flex->flexDesc);
            record.target[0] = flex->target0;
            record.target[1] = flex->target1;
            record.target[2] = flex->target2;
            record.target[3] = flex->target3;
            record.flexPair = flex->flexPair;
            record.wrinkle = wrinkle;
            record.scale = flexConverted_ ? flexScale_ : 1.0f;
            const uint16_t recordIndex = static_cast<uint16_t>(out_->flexRecords.size());
            out_->flexRecords.push_back(record);
            const size_t stride = wrinkle ? kMdlVertAnimWrinkleBytes : kMdlVertAnimBytes;
            const uint8_t* records = bytes.array<uint8_t>(bytes.offsetOf(flex) + flex->vertIndex, int64_t{flex->numVerts} * static_cast<int64_t>(stride));
            if (!records && flex->numVerts > 0) return fail("flex vertex animations do not fit");
            for (int i = 0; i < flex->numVerts; ++i) {
                const uint8_t* bytesOfRecord = records + i * stride;
                const auto word = [&](size_t offset) { return static_cast<uint16_t>(bytesOfRecord[offset] | (bytesOfRecord[offset + 1] << 8)); };
                const auto scalar = [&](size_t offset) {
                    return flexConverted_ ? static_cast<float>(static_cast<int16_t>(word(offset))) : halfToFloat(word(offset));
                };
                FlexEntry entry;
                entry.meshVertex = word(0);
                entry.flexDesc = static_cast<uint16_t>(flex->flexDesc);
                entry.record = recordIndex;
                entry.speed = bytesOfRecord[2];
                entry.side = bytesOfRecord[3];
                entry.position = {scalar(4), scalar(6), scalar(8)};
                entry.normal = {scalar(10), scalar(12), scalar(14)};
                entry.wrinkle = wrinkle ? scalar(16) : 0.0f;
                entries->push_back(entry);
            }
        }
        std::stable_sort(entries->begin(), entries->end(), [](const FlexEntry& a, const FlexEntry& b) { return a.meshVertex < b.meshVertex; });
        return true;
    }

    bool buildLod(int lod) {
        LodData& data = out_->lods[static_cast<size_t>(lod)];
        firstFlexOfGroup_ = 0;
        data.decalBoneRemap.assign(static_cast<size_t>(out_->numBones), -1);
        const bool built = forEachMesh([&](int b, int m, int k, const MdlModel& model, const MdlMesh& mesh, int meshId) {
            const VtxBodyPart* vtxBodyPart = vtx_.bodyPart(b);
            const VtxModel* vtxModel = vtxBodyPart ? vtx_.model(*vtxBodyPart, m) : nullptr;
            const VtxModelLod* vtxLod = vtxModel ? vtx_.lod(*vtxModel, lod) : nullptr;
            const VtxMesh* vtxMesh = vtxLod ? vtx_.mesh(*vtxLod, k) : nullptr;
            if (!vtxMesh) return fail(format("LOD %d: mesh %d/%d/%d is missing from the .vtx", lod, b, m, k));
            if (model.vertexIndex < 0 || model.vertexIndex % kVvdVertexBytes != 0) return fail(format("model %d/%d: vertex index %d", b, m, model.vertexIndex));
            const int64_t meshBase = model.vertexIndex / kVvdVertexBytes + mesh.vertexOffset;
            for (int g = 0; g < vtxMesh->numStripGroups; ++g) {
                const VtxStripGroup* group = vtx_.stripGroup(*vtxMesh, g);
                if (!group) return fail(format("LOD %d: strip group %d/%d/%d/%d does not fit", lod, b, m, k, g));
                GroupContext context{&data, &mesh, &flexByMesh_[static_cast<size_t>(meshId)], meshBase, b, m, k, meshId};
                if (!buildGroup(*group, context)) return false;
            }
            return true;
        });
        if (!built) return false;
        if (data.decalBoneCount == 0) data.decalBoneRemap.clear();
        out_->decalBonesOverflow = out_->decalBonesOverflow || data.decalBoneCount + 1 > hardwareBones_;
        return true;
    }

    struct GroupContext {
        LodData* lod;
        const MdlMesh* mesh;
        const std::vector<FlexEntry>* flexes;
        int64_t meshBase;
        int bodyPart, model, meshInModel, meshId;
    };

    bool buildGroup(const VtxStripGroup& group, const GroupContext& context) {
        const VtxVertex* vtxVertices = vtx_.vertices(group);
        const VtxIndex* vtxIndices = vtx_.indices(group);
        if ((!vtxVertices && group.numVerts) || (!vtxIndices && group.numIndices)) return fail("a strip group's vertices or indices do not fit");

        // Group vertices, in the .vtx's order, from the .vvd.
        groupVertices_.resize(static_cast<size_t>(group.numVerts));
        groupBones_.resize(groupVertices_.size());
        groupMeshVertex_.resize(groupVertices_.size());
        bool refused = false;
        for (int i = 0; i < group.numVerts; ++i) {
            const int64_t raw = source_.rawIndex(context.meshBase + vtxVertices[i].origMeshVertId);
            if (raw < 0) return fail(format("mesh %d: vertex %u is outside the .vvd", context.meshId, vtxVertices[i].origMeshVertId));
            const VvdVertex& file = source_.vertex(raw);
            SourceVertex& vertex = groupVertices_[static_cast<size_t>(i)];
            vertex = {};
            vertex.position = file.position;
            vertex.normal = file.normal;
            vertex.tangent = source_.tangent(raw);
            vertex.u = file.u;
            vertex.v = file.v;
            vertex.numBones = static_cast<uint8_t>(std::clamp<int>(file.numBones, 1, kMaxBonesPerVertex));
            VertexBones& bones = groupBones_[static_cast<size_t>(i)];
            bones.count = vertex.numBones;
            bones.fileCount = file.numBones;
            for (int k = 0; k < vertex.numBones; ++k) {
                const uint8_t bone = static_cast<uint8_t>(file.bone[k]);
                if (bone >= out_->numBones) return fail(format("mesh %d: vertex bone %u of %d", context.meshId, bone, out_->numBones));
                vertex.bone[k] = bone;
                bones.bone[k] = bone;
                vertex.weight[k] = file.numBones ? file.weight[k] : 1.0f;
            }
            if (!file.numBones) vertex.weight[0] = 1.0f;
            float stored[kMaxBonesPerVertex];
            std::copy(vertex.weight, vertex.weight + kMaxBonesPerVertex, stored);
            refused = refused || !normalizeBoneWeights(stored, vertex.numBones, file.numBones);
            groupMeshVertex_[static_cast<size_t>(i)] = vtxVertices[i].origMeshVertId;
        }

        // Stock refuses a skinned group with a vertex whose weights do not sum to one (R_AddVertexToMesh) and builds nothing for it.
        if (refused && !rigid_) return true;

        if (!collectTriangles(group, vtxIndices)) return false;
        const size_t triangleCount = triangles_.size() / 3;
        out_->sourceTriangles += triangleCount;
        out_->sourceVertices += static_cast<uint64_t>(group.numVerts);

        PalettePlan plan;
        if (rigid_) {
            plan.palettes.emplace_back();
            plan.trianglePalette.assign(triangleCount, 0);
            plan.triangleWeightClass.assign(triangleCount, 1);
        } else {
            planPalettes(groupBones_.data(), triangles_.data(), triangleCount, out_->numBones, hardwareBones_, paletteOrder_, &plan);
        }

        LodData& lod = *context.lod;
        GroupData data;
        data.bodyPart = context.bodyPart;
        data.model = context.model;
        data.mesh = context.meshInModel;
        data.meshId = context.meshId;
        data.textureSlot = context.mesh->material;
        data.flags = rigid_ ? 0 : kGroupHardwareSkinned;
        if (context.mesh->numFlexes > 0) data.flags |= kGroupFlexed | kGroupDeltaFlexed;
        data.firstVertex = static_cast<uint32_t>(lod.vertices.size());
        data.firstRange = static_cast<uint32_t>(lod.ranges.size());
        data.triangleCount = static_cast<uint32_t>(triangleCount);
        data.sourceVertexCount = static_cast<uint32_t>(group.numVerts);
        data.firstMeshVertex = static_cast<uint32_t>(lod.meshVertexMap.size());
        if (!groupMeshVertex_.empty()) {
            lod.meshVertexMap.insert(lod.meshVertexMap.end(), groupMeshVertex_.begin(), groupMeshVertex_.end());
            lod.meshVertexMap.insert(lod.meshVertexMap.end(), kMeshVertexMapPadding, groupMeshVertex_.back());
        }
        data.eyeball = context.mesh->materialType == kMeshMaterialEyes ? eyeOfMesh(context.meshId) : -1;
        if (keepDecalGeometry_ && !keepDecalRun(group, vtxIndices, *context.flexes, &lod, &data)) return false;

        emitBatches(plan, context, &lod, &data);
        data.vertexCount = static_cast<uint32_t>(lod.vertices.size()) - data.firstVertex;
        data.numRanges = static_cast<uint32_t>(lod.ranges.size()) - data.firstRange;
        out_->builtVertices += data.vertexCount;
        lod.groups.push_back(data);
        return true;
    }

    // The group as the decal code reads it: the .vtx's vertices with their model bones, and the triangles stock's decal pass takes from its strips.
    bool keepDecalRun(const VtxStripGroup& group, const VtxIndex* indices, const std::vector<FlexEntry>& flexes, LodData* lod, GroupData* data) {
        data->firstDecalVertex = static_cast<uint32_t>(lod->decalVertices.size());
        data->firstDecalIndex = static_cast<uint32_t>(lod->decalIndices.size());
        for (size_t i = 0; i < groupVertices_.size(); ++i) {
            const SourceVertex& source = groupVertices_[i];
            DecalVertex vertex{source.position, source.normal, {}, source.numBones, {}};
            for (int k = 0; k < source.numBones; ++k) {
                vertex.bone[k] = source.bone[k];
                vertex.weight[k] = source.weight[k];
            }
            lod->decalVertices.push_back(vertex);
        }
        data->firstDecalFlexDelta = static_cast<uint32_t>(lod->decalFlexDeltas.size());
        for (size_t i = 0; i < groupVertices_.size(); ++i) addFlexesOf(flexes, groupMeshVertex_[i], static_cast<uint32_t>(i), &lod->decalFlexDeltas);
        data->numDecalFlexDeltas = static_cast<uint32_t>(lod->decalFlexDeltas.size()) - data->firstDecalFlexDelta;
        std::stable_sort(lod->decalFlexDeltas.begin() + data->firstDecalFlexDelta, lod->decalFlexDeltas.end(), byRecord);
        for (int s = 0, strips = vtx_.stripCount(group); s < strips; ++s) {
            const VtxStrip* strip = vtx_.strip(group, s);
            if (!strip || strip->numIndices < 0 || strip->indexOffset < 0 || int64_t{strip->indexOffset} + strip->numIndices > group.numIndices)
                return fail("a strip's indices do not fit its group");
            appendDecalStripTriangles((strip->flags & kStripTriStrip) != 0, indices + strip->indexOffset, strip->numIndices, &lod->decalIndices);
        }
        dropTrianglesOutside(group.numVerts, data->firstDecalIndex, &lod->decalIndices);
        data->decalIndexCount = static_cast<uint32_t>(lod->decalIndices.size()) - data->firstDecalIndex;
        return true;
    }

    bool collectTriangles(const VtxStripGroup& group, const VtxIndex* indices) {
        triangles_.clear();
        triangleFirstBone_.clear();
        // A damaged file can name vertices the group does not have.
        const auto add = [&](uint16_t a, uint16_t b, uint16_t c) {
            if (std::max({a, b, c}) >= group.numVerts) return;
            triangleFirstBone_.push_back(firstBone_);
            triangles_.insert(triangles_.end(), {a, b, c});
        };
        for (int s = 0, strips = vtx_.stripCount(group); s < strips; ++s) {
            const VtxStrip* strip = vtx_.strip(group, s);
            if (!strip || strip->numIndices < 0 || strip->indexOffset < 0 || int64_t{strip->indexOffset} + strip->numIndices > group.numIndices)
                return fail("a strip's indices do not fit its group");
            loadFirstBone(*strip);
            if (strip->flags & kStripTriStrip) {
                for (int i = 0; i + 2 < strip->numIndices; ++i) {
                    const uint16_t a = indices[strip->indexOffset + i].value, b = indices[strip->indexOffset + i + 1].value, c = indices[strip->indexOffset + i + 2].value;
                    if (a == b || b == c || a == c) continue;
                    if (i & 1) add(a, c, b);
                    else add(a, b, c);
                }
            } else {
                const VtxIndex* list = indices + strip->indexOffset;
                for (int i = 0; i + 2 < strip->numIndices; i += 3) add(list[i].value, list[i + 1].value, list[i + 2].value);
            }
        }
        return true;
    }

    // The bone the strip puts in slot 0, as stock carries its changes out (0x114E3). It stays there until another strip does.
    void loadFirstBone(const VtxStrip& strip) {
        const VtxBoneStateChange* changes = vtx_.boneStateChanges(strip);
        for (int i = 0; changes && i < strip.numBoneStateChanges && changes[i].newBoneId >= 0; ++i)
            if (changes[i].hardwareId == 0 && changes[i].newBoneId < out_->numBones) firstBone_ = static_cast<uint16_t>(changes[i].newBoneId);
    }

    uint16_t internPalette(const std::vector<uint16_t>& bones) {
        const auto found = paletteIds_.find(bones);
        if (found != paletteIds_.end()) return found->second;
        BonePalette palette;
        palette.bones = bones;
        const uint16_t id = static_cast<uint16_t>(out_->palettes.size());
        palette.skinning = skinningIds_.try_emplace(std::vector<uint16_t>(bones.begin() + 1, bones.end()), id).first->second;
        out_->palettes.push_back(std::move(palette));
        paletteIds_.emplace(bones, id);
        return id;
    }

    // Lays the group out batch by batch: one vertex run per palette, in source triangle order, and an index range for each
    // bone the .vtx has in slot 0 on the way.
    void emitBatches(const PalettePlan& plan, const GroupContext& context, LodData* lod, GroupData* group) {
        std::vector<std::vector<uint32_t>> trianglesOfPalette(plan.palettes.size());
        for (uint32_t t = 0; t < plan.trianglePalette.size(); ++t) trianglesOfPalette[plan.trianglePalette[t]].push_back(t);

        std::vector<int32_t> slotOfBone(kBoneIdLimit);
        for (size_t p = 0; p < plan.palettes.size(); ++p) {
            if (trianglesOfPalette[p].empty()) continue;
            std::vector<uint16_t> palette = plan.palettes[p];
            if (!rigid_) {
                std::fill(slotOfBone.begin(), slotOfBone.end(), -1);
                for (size_t slot = 1; slot < plan.palettes[p].size(); ++slot) slotOfBone[plan.palettes[p][slot]] = static_cast<int32_t>(slot);
            }
            std::fill(remap_.begin(), remap_.end(), -1);
            remap_.resize(groupVertices_.size(), -1);
            const uint32_t baseVertex = static_cast<uint32_t>(lod->vertices.size());
            const size_t firstRange = lod->ranges.size();

            uint8_t weightClass = 1;
            for (const uint32_t t : trianglesOfPalette[p]) {
                if (lod->ranges.size() == firstRange || (!rigid_ && triangleFirstBone_[t] != palette[0])) {
                    if (!rigid_) palette[0] = triangleFirstBone_[t];
                    lod->ranges.push_back({baseVertex, static_cast<uint32_t>(lod->indices.size()), 0, rigid_ ? kNoPalette : internPalette(palette), 0});
                }
                lod->ranges.back().indexCount += 3;
                weightClass = std::max(weightClass, plan.triangleWeightClass[t]);
                for (int corner = 0; corner < 3; ++corner) {
                    const uint16_t groupVertex = triangles_[size_t{t} * 3 + corner];
                    int32_t& emitted = remap_[groupVertex];
                    if (emitted < 0) {
                        emitted = static_cast<int32_t>(lod->vertices.size() - baseVertex);
                        lod->vertices.push_back(slotted(groupVertices_[groupVertex], groupBones_[groupVertex], slotOfBone));
                        attachFlexes(context, groupVertex, static_cast<uint32_t>(lod->vertices.size() - 1) - group->firstVertex, lod);
                    }
                    lod->indices.push_back(static_cast<uint16_t>(emitted));
                }
            }
            for (size_t r = firstRange; r < lod->ranges.size(); ++r) lod->ranges[r].weightClass = rigid_ ? uint8_t{0} : weightClass;
        }
        sortFlexDeltas(lod, group);
    }

    // The vertex as the palette stores it: bones named by slot, weights scaled to sum to one as stock stores them. A rigid model's vertices all
    // use matrix 0.
    SourceVertex slotted(SourceVertex vertex, const VertexBones& bones, const std::vector<int32_t>& slotOfBone) const {
        if (rigid_) {
            vertex.numBones = 1;
            vertex.bone[0] = 0;
            vertex.weight[0] = 1.0f;
            vertex.weight[1] = vertex.weight[2] = 0.0f;
            return vertex;
        }
        normalizeBoneWeights(vertex.weight, vertex.numBones, bones.fileCount);
        for (int k = 0; k < vertex.numBones; ++k) vertex.bone[k] = static_cast<uint8_t>(slotOfBone[vertex.bone[k]]);
        return vertex;
    }

    // A bone with a non-zero weight on a flexed vertex gets the next decal slot the first time it is seen, in the order of
    // the vertex's bone slots (slot 0 stays free). Stock 0x18005FFA0 skips bones whose weight is exactly zero.
    static void registerDecalBones(const VertexBones& bones, const SourceVertex& vertex, LodData* lod) {
        for (int k = 0; k < bones.count; ++k) {
            if (vertex.weight[k] == 0.0f) continue;
            int32_t& slot = lod->decalBoneRemap[bones.bone[k]];
            if (slot < 0) slot = ++lod->decalBoneCount;
        }
    }

    void attachFlexes(const GroupContext& context, uint16_t groupVertex, uint32_t runVertex, LodData* lod) {
        if (context.flexes->empty()) return;
        if (addFlexesOf(*context.flexes, groupMeshVertex_[groupVertex], runVertex, &lod->flexDeltas))
            registerDecalBones(groupBones_[groupVertex], groupVertices_[groupVertex], lod);
    }

    // The deltas of one vertex of the mesh, as those of `vertex`. False when no flex moves it.
    static bool addFlexesOf(const std::vector<FlexEntry>& flexes, uint32_t meshVertex, uint32_t vertex, std::vector<FlexDelta>* out) {
        const auto first = std::lower_bound(flexes.begin(), flexes.end(), meshVertex, [](const FlexEntry& entry, uint32_t id) { return entry.meshVertex < id; });
        auto entry = first;
        for (; entry != flexes.end() && entry->meshVertex == meshVertex; ++entry)
            out->push_back({vertex, entry->flexDesc, entry->record, entry->speed, entry->side, entry->position, entry->normal, entry->wrinkle});
        return entry != first;
    }

    static bool byRecord(const FlexDelta& a, const FlexDelta& b) { return a.record < b.record; }

    void sortFlexDeltas(LodData* lod, GroupData* group) {
        group->firstFlexDelta = firstFlexOfGroup_;
        group->numFlexDeltas = static_cast<uint32_t>(lod->flexDeltas.size()) - firstFlexOfGroup_;
        std::stable_sort(lod->flexDeltas.begin() + group->firstFlexDelta, lod->flexDeltas.end(), byRecord);
        firstFlexOfGroup_ = static_cast<uint32_t>(lod->flexDeltas.size());
    }

    const MdlView& mdl_;
    const VvdView& vvd_;
    const VtxView& vtx_;
    ModelData* out_;
    const int hardwareBones_;
    const PaletteOrder paletteOrder_;
    const bool keepDecalGeometry_;
    std::string* error_ = nullptr;
    VertexSource source_;
    bool rigid_ = false;
    bool flexConverted_ = false;
    float flexScale_ = kDefaultVertAnimScale;
    std::vector<std::vector<FlexEntry>> flexByMesh_;
    std::map<std::vector<uint16_t>, uint16_t> paletteIds_, skinningIds_;

    // Scratch of the group being built.
    std::vector<SourceVertex> groupVertices_;
    std::vector<VertexBones> groupBones_;
    std::vector<uint16_t> groupMeshVertex_;
    std::vector<uint16_t> triangles_;
    std::vector<uint16_t> triangleFirstBone_;
    uint16_t firstBone_ = 0;
    std::vector<int32_t> remap_;
    uint32_t firstFlexOfGroup_ = 0;
};

}   // namespace

bool prepareModel(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, const BuildOptions& options, ModelData* out, std::string* error) {
    std::string ignored;
    ModelBuilder builder(mdl, vvd, vtx, options, out);
    return builder.run(error ? error : &ignored);
}

}   // namespace sr
