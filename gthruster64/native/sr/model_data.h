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

// One vertex-animation record of a flex (mstudiovertanim_t), resolved to the vertex of the group's run.
struct FlexDelta {
    uint32_t vertex;                 // index within the group's vertex run
    uint16_t flexDesc;               // the flex controller weight that drives it
    uint8_t speed, side;
    Vec3 position, normal;
    float wrinkle;
};

struct GroupData {
    int32_t bodyPart = 0, model = 0, mesh = 0;   // where the group lives in the .mdl
    int32_t meshId = 0;                          // index of the mesh among all meshes of the model (studiohwdata mesh slot)
    int32_t textureSlot = 0;                     // mstudiomesh_t::material: a skin-ref slot
    int32_t flags = 0;                           // MeshGroupFlag bits
    uint32_t firstVertex = 0, vertexCount = 0;   // the group's run in LodData::vertices (all its batches)
    uint32_t firstRange = 0, numRanges = 0;      // in LodData::ranges
    uint32_t firstFlexDelta = 0, numFlexDeltas = 0;   // in LodData::flexDeltas, sorted by flex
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
    // Totals for the report.
    uint64_t sourceTriangles = 0, builtVertices = 0, sourceVertices = 0;
};

// Builds `out` from the model's three files. The first LOD built is the header's rootLOD, clamped to the .vtx's LODs
// (as stock). Returns false with a reason when the files disagree with each other in a way the reader cannot follow.
bool prepareModel(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, const BuildOptions& options, ModelData* out, std::string* error);

}   // namespace sr
