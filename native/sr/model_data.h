// The CPU build result of one model (docs/studiorender-rewrite.md 3.2): per LOD, the model's strip groups with their
// vertices, indices and draw ranges, and the bone palettes the ranges skin with.
//
// prepareModel() reads the three model files and nothing else (no material, no device object), so it can run on a worker.
// Nothing here points into the files: the build copies what it keeps.
//
// How a draw is described. A group is one VTX strip group of one mesh. Its triangles are split into batches, one per
// bone palette (the bones a draw can reach through the vertex shader's constant slots). A batch is one range, one
// indexed draw:
//     DrawIndexed(indexCount, firstIndex, baseVertex)
// with the palette bound first. Vertices carry their palette slot, not the model bone: the restriping that stock
// leaves to the VTX strips' bone state changes is done once here, for the palette size of the hardware.
#pragma once
#include "bone_pose.h"
#include "mdl_view.h"
#include "model_restrip.h"
#include "vertex_format.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

constexpr int kStockHardwareBones = 53;          // constant slots for bone matrices (stock refuses slots above 0x34)
constexpr uint16_t kNoPalette = 0xFFFF;          // a rigid model: one matrix, no palette
constexpr int kMinHardwareBones = 10;            // three vertices of three bones each must fit one palette, behind slot 0

struct BuildOptions {
    int hardwareBones = kStockHardwareBones;     // palette size; a test lowers it to force the restriping on every skinned model
    bool keepDecalGeometry = false;              // keep the .vtx order vertices and triangles decals are projected onto (LodData::decalVertices)
    PaletteOrder paletteOrder = PaletteOrder::Sequential;   // see model_restrip.h; Sequential draws every triangle in the .vtx's order
};

// slot -> model bone. Slot 0 is the .vtx's (model_restrip.h), the vertices name the others.
struct BonePalette {
    std::vector<uint16_t> bones;
    uint16_t skinning = 0;   // the first palette with the same bones from slot 1 on: palettes with equal numbers skin alike
};

// Triangles of a group with one palette. Ranges that follow each other with one base vertex differ only in slot 0 (joins): a material that
// does not read the model matrix draws them as one.
struct DrawRange {
    uint32_t baseVertex = 0;         // first vertex of the batch, in the LOD's vertex array
    uint32_t firstIndex = 0;         // in the LOD's index array; the indices are relative to baseVertex
    uint32_t indexCount = 0;
    uint16_t palette = kNoPalette;   // index into ModelData::palettes
    uint8_t weightClass = 0;         // most bones on one vertex of the range: 1 to 3; 0 for a rigid model
};

// A flex of a mesh (mstudioflex_t) as the weight stage reads it (stock 13B30 and 26140).
struct FlexRecord {
    uint16_t flexDesc = 0;           // the flex controller weight that drives it
    float target[4] = {};            // the ramp the controller weight is mapped through
    int32_t flexPair = 0;            // second controller of a left/right pair, 0 for none
    bool wrinkle = false;
    float scale = 1.0f;              // multiplies the deltas: the fixed-point scale of converted data, 1 for float data
};

// One vertex-animation record of a flex (mstudiovertanim_t), resolved to the vertex of the group's run. Position and
// normal are the stored values: the model's float values, or for converted data the raw fixed-point integers (FlexRecord::scale applies).
struct FlexDelta {
    uint32_t vertex;                 // index within the group's vertex run
    uint16_t flexDesc;               // the flex controller weight that drives it
    uint16_t record;                 // index into ModelData::flexRecords
    uint8_t speed, side;
    Vec3 position, normal;
    float wrinkle;
};

// A vertex of a strip group in the .vtx's order, with model bones, as the decal code projects onto it. 40 bytes.
struct DecalVertex {
    Vec3 position, normal;
    uint8_t bone[3];
    uint8_t numBones;
    float weight[3];
};
static_assert(sizeof(DecalVertex) == 40, "decal runs are sized by this");

// An eyeball of the .mdl and the mesh drawn with it (stock 0FFC0 and 24ED0 build the eye's projection from the record).
struct EyeData {
    int32_t bodyPart = 0, model = 0, index = 0;   // the eyeball's place: model `model` of body part `bodyPart`, eyeball `index`
    int32_t meshId = -1;                          // mesh with materialType 1 and materialParam == index; -1 when the model draws none
    MdlEyeball record{};
};

// Which models and meshes a body value and a skin select, copied out of the .mdl so that draw code never reads it.
struct BodyPartData {
    int32_t base = 1, numModels = 0;
    uint32_t firstModel = 0;                     // in BodyTable::models
};

struct ModelSpan {
    uint32_t firstMesh = 0, numMeshes = 0;       // mesh ids, which run in file order
};

struct BodyTable {
    std::vector<BodyPartData> bodyParts;
    std::vector<ModelSpan> models;
    int numSkinRef = 0, numSkinFamilies = 0;
    std::vector<int16_t> skinRef;                // numSkinFamilies rows of numSkinRef texture indices

    // The model a body part shows for `body` (stock 04570), as its number in the part; -1 when the body part has no models.
    int selectedIndex(size_t bodyPart, int body) const {
        const BodyPartData& part = bodyParts[bodyPart];
        if (part.numModels <= 0) return -1;
        return (std::max)((body / (part.base > 0 ? part.base : 1)) % part.numModels, 0);
    }
    const ModelSpan* selectModel(size_t bodyPart, int body) const {
        const int index = selectedIndex(bodyPart, body);
        return index < 0 ? nullptr : &models[bodyParts[bodyPart].firstModel + static_cast<uint32_t>(index)];
    }
    // How many body values there are until they select the same models again; 0 when the parts do not count through them in the usual way.
    int distinctBodies() const {
        int64_t values = 1;
        for (const BodyPartData& part : bodyParts) values = (std::max)(values, static_cast<int64_t>((std::max)(part.base, 1)) * (std::max)(part.numModels, 1));
        const bool regular = values <= INT32_MAX && std::all_of(bodyParts.begin(), bodyParts.end(), [&](const BodyPartData& part) {
            return values % (static_cast<int64_t>((std::max)(part.base, 1)) * (std::max)(part.numModels, 1)) == 0;
        });
        return regular ? static_cast<int>(values) : 0;
    }
    // Texture index of a mesh's skin-ref slot in a skin family (a family out of range uses the first).
    int textureOf(int skin, int slot) const {
        if (numSkinRef == 0 || slot < 0 || slot >= numSkinRef) return 0;
        const int family = skin >= 0 && skin < numSkinFamilies ? skin : 0;
        return skinRef[static_cast<size_t>(family) * static_cast<size_t>(numSkinRef) + static_cast<size_t>(slot)];
    }
};

// Entries stock adds after a group's vertex map, each a copy of the last (studiorender 648AA).
constexpr uint32_t kMeshVertexMapPadding = 4;

struct GroupData {
    int32_t bodyPart = 0, model = 0, mesh = 0;   // where the group lives in the .mdl
    int32_t meshId = 0;                          // index of the mesh among all meshes of the model (studiohwdata mesh slot)
    int32_t textureSlot = 0;                     // mstudiomesh_t::material: a skin-ref slot
    int32_t flags = 0;                           // MeshGroupFlag bits
    uint32_t firstVertex = 0, vertexCount = 0;   // the group's run in LodData::vertices (all its batches)
    uint32_t firstRange = 0, numRanges = 0;      // in LodData::ranges
    uint32_t firstFlexDelta = 0, numFlexDeltas = 0;   // in LodData::flexDeltas, sorted by flex
    int32_t eyeball = -1;                        // index into ModelData::eyes for the group of an eye mesh, else -1
    uint32_t firstDecalVertex = 0, firstDecalIndex = 0;   // in LodData::decalVertices / decalIndices (sourceVertexCount vertices and decalIndexCount indices); only with keepDecalGeometry
    uint32_t decalIndexCount = 0;
    uint32_t firstDecalFlexDelta = 0, numDecalFlexDeltas = 0;
    uint32_t sourceVertexCount = 0;              // the .vtx group's vertex count: stock's studiomeshgroup_t::m_NumVertices
    uint32_t firstMeshVertex = 0;                // in LodData::meshVertexMap: sourceVertexCount entries plus the padding
    uint32_t triangleCount = 0;
};

struct LodData {
    float switchPoint = 0;
    std::vector<SourceVertex> vertices;
    std::vector<uint16_t> indices;
    std::vector<DrawRange> ranges;
    std::vector<GroupData> groups;
    std::vector<FlexDelta> flexDeltas;
    // Per group, the mesh vertex of each .vtx vertex (origMeshVertId), then kMeshVertexMapPadding copies of the last one, as
    // stock's studiomeshgroup_t::m_pGroupIndexToMeshIndex. The engine lights static props through it (engine.dll 10EFE0).
    std::vector<uint16_t> meshVertexMap;
    std::vector<DecalVertex> decalVertices;
    std::vector<FlexDelta> decalFlexDeltas;      // as flexDeltas, by the group's decal vertex; only with keepDecalGeometry
    std::vector<uint16_t> decalIndices;          // group-local triangle list in the order stock's decal pass reads the strips (decal_triangles.h)
    // Hardware morphing of decals (stock 60430): model bone -> 1-based slot, -1 for a bone no flexed vertex uses.
    // Slot 0 is reserved. Empty when the LOD has no flexed vertex.
    std::vector<int32_t> decalBoneRemap;
    int32_t decalBoneCount = 0;
};

struct ModelData {
    std::string name;
    int numBones = 0;
    int rootLod = 0;
    int numLods = 0;                 // of the .vtx; lods[0 .. rootLod) stay empty
    int numMeshes = 0;
    int hardwareBones = kStockHardwareBones;
    std::vector<BonePalette> palettes;
    std::vector<BonePose> bonePoses;             // per bone of the file; empty for a static prop
    std::vector<LodData> lods;
    std::vector<EyeData> eyes;
    BodyTable body;
    std::vector<FlexRecord> flexRecords;         // every mesh's flexes in file order
    // Per bone of the file, how far from the bone's origin the vertices it moves lie in the pose of the file, over every LOD
    // (negative: it moves none), and by how much the flexes can add to that at full weight. What bounds a posed model.
    std::vector<float> boneReach, boneFlexReach;
    // The box of the vertices as the first bone's matrix is applied to them: what a static prop's model-to-world matrix moves.
    Vec3 meshLow{0, 0, 0}, meshHigh{-1, -1, -1};     // empty: high below low
    bool decalBonesOverflow = false;             // flexed vertices use more bones than the hardware has slots for (stock warns and goes on)
    // Totals for the report.
    uint64_t sourceTriangles = 0, builtVertices = 0, sourceVertices = 0;
};

// Builds `out` from the model's three files. The first LOD built is the header's rootLOD, clamped to the .vtx's LODs
// (as stock). Returns false with a reason when the files disagree with each other in a way the reader cannot follow.
bool prepareModel(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, const BuildOptions& options, ModelData* out, std::string* error);

}   // namespace sr
