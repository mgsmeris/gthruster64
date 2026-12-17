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
#include "mdl_view.h"
#include "model_restrip.h"
#include "vertex_format.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sr {

constexpr int kStockHardwareBones = 53;          // constant slots for bone matrices (stock refuses slots above 0x34)
constexpr uint16_t kNoPalette = 0xFFFF;          // a rigid model: one matrix, no palette
constexpr int kMinHardwareBones = 9;             // three vertices of three bones each must fit one palette

struct BuildOptions {
    int hardwareBones = kStockHardwareBones;     // palette size; a test lowers it to force the restriping on every skinned model
    bool keepDecalGeometry = false;              // keep the .vtx order vertices and triangles decals are projected onto (LodData::decalVertices)
    PaletteOrder paletteOrder = PaletteOrder::Sequential;   // see model_restrip.h; Sequential draws every triangle in the .vtx's order
};

// slot -> model bone. A palette whose slot i holds bone i is the identity: no per-draw map is needed.
struct BonePalette {
    std::vector<uint16_t> bones;
    bool identity = false;
};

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

struct GroupData {
    int32_t bodyPart = 0, model = 0, mesh = 0;   // where the group lives in the .mdl
    int32_t meshId = 0;                          // index of the mesh among all meshes of the model (studiohwdata mesh slot)
    int32_t textureSlot = 0;                     // mstudiomesh_t::material: a skin-ref slot
    int32_t flags = 0;                           // MeshGroupFlag bits
    uint32_t firstVertex = 0, vertexCount = 0;   // the group's run in LodData::vertices (all its batches)
    uint32_t firstRange = 0, numRanges = 0;      // in LodData::ranges
    uint32_t firstFlexDelta = 0, numFlexDeltas = 0;   // in LodData::flexDeltas, sorted by flex
    int32_t eyeball = -1;                        // index into ModelData::eyes for the group of an eye mesh, else -1
    uint32_t firstDecalVertex = 0, firstDecalIndex = 0;   // in LodData::decalVertices / decalIndices (sourceVertexCount and triangleCount * 3 of them); only with keepDecalGeometry
    uint32_t sourceVertexCount = 0;              // the .vtx group's vertex count: stock's studiomeshgroup_t::m_NumVertices
    uint32_t triangleCount = 0;
};

struct LodData {
    float switchPoint = 0;
    std::vector<SourceVertex> vertices;
    std::vector<uint16_t> indices;
    std::vector<DrawRange> ranges;
    std::vector<GroupData> groups;
    std::vector<FlexDelta> flexDeltas;
    std::vector<DecalVertex> decalVertices;
    std::vector<uint16_t> decalIndices;          // group-local triangle list, the .vtx's order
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
    std::vector<LodData> lods;
    std::vector<EyeData> eyes;
    std::vector<FlexRecord> flexRecords;         // every mesh's flexes in file order
    bool decalBonesOverflow = false;             // flexed vertices use more bones than the hardware has slots for (stock warns and goes on)
    // Totals for the report.
    uint64_t sourceTriangles = 0, builtVertices = 0, sourceVertices = 0;
};

// Builds `out` from the model's three files. The first LOD built is the header's rootLOD, clamped to the .vtx's LODs
// (as stock). Returns false with a reason when the files disagree with each other in a way the reader cannot follow.
bool prepareModel(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, const BuildOptions& options, ModelData* out, std::string* error);

}   // namespace sr
