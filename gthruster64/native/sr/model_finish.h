// Publishing a built model: resolving its materials, choosing the vertex format of each group, creating the geometry
// and filling the studiohwdata_t the engine holds (docs/studiorender-rewrite.md 3.3, 4.3).
//
// The engine and B2 own a StudioHardwareData of 0x18 bytes and read its first fields (root LOD, LOD count, and per LOD
// the switch point and the material arrays; docs/studiorender-rewrite.md 3.1). Everything below those fields is ours:
// StudioLodData::geometry points at a LodGeometry, and `lods` points into the HardwareModel that owns it, which is how
// unloadModel() finds its object again from nothing but the studiohwdata_t.
#pragma once
#include "geometry_api.h"

#include <array>
#include <string>

namespace sr {

// A range of the LOD's geometry as the draw code sees it (blob-relative, see BlobRange).
struct HwRange {
    uint32_t baseVertex, firstIndex, indexCount;
    uint16_t palette;
    uint8_t weightClass;
};

struct HwGroup {
    uint32_t geometry = 0;           // index into LodGeometry::geometries
    uint32_t firstRange = 0, numRanges = 0;
    int32_t flags = 0;               // MeshGroupFlag bits
    int32_t textureSlot = 0;         // skin-ref slot of the mesh
    int32_t bodyPart = 0, model = 0, mesh = 0;
    uint32_t vertexCount = 0, triangleCount = 0;
    uint32_t sourceVertexCount = 0;  // see GroupData
    int32_t eyeball = -1;            // index into HardwareModel::eyes
    uint32_t firstFlexDelta = 0, numFlexDeltas = 0;
};

struct MeshSpan {
    uint32_t firstGroup = 0, numGroups = 0;
};

// One LOD's drawable data. Groups are in mesh order; `meshes[meshId]` spans the groups of one mesh.
struct LodGeometry {
    std::vector<GeometryHandle> geometries;
    std::vector<HwGroup> groups;
    std::vector<HwRange> ranges;
    std::vector<MeshSpan> meshes;
    std::vector<FlexDelta> flexDeltas;
    std::vector<int32_t> decalBoneRemap;        // StudioLodData::hwMorphDecalBoneRemap points here
};

// The object behind a published studiohwdata_t. `lods` must stay the first member (see the file comment).
struct HardwareModel {
    std::array<StudioLodData, kMaxLods> lods{};
    std::array<LodGeometry, kMaxLods> lodGeometry{};
    // The stock mesh data tree the engine walks to count vertices (StudioLodData::meshData): per LOD, one entry per mesh
    // of the model, each pointing at its groups. Only numVertices, flags and numStrips are filled.
    std::array<std::vector<StudioMeshData>, kMaxLods> stockMeshes;
    std::array<std::vector<StudioMeshGroup>, kMaxLods> stockGroups;
    std::vector<EyeData> eyes;
    std::vector<BonePalette> palettes;          // shared by every LOD's ranges
    std::vector<void*> materials;               // per texture of the .mdl
    std::vector<int32_t> materialFlags;
    GeometryService* service = nullptr;

    explicit HardwareModel(GeometryService* geometryService) : service(geometryService) {}
    HardwareModel(const HardwareModel&) = delete;
    HardwareModel& operator=(const HardwareModel&) = delete;
    ~HardwareModel() {
        for (const LodGeometry& lod : lodGeometry)
            for (const GeometryHandle handle : lod.geometries) service->releaseGeometry(handle);
    }
};

struct FinishResult {
    uint32_t headerFlagsToSet = 0;               // bits the materials add to studiohdr_t::flags (stock writes them at LoadModel)
    uint32_t geometries = 0;
    uint64_t vertexBytes = 0, indexBytes = 0;
    bool resident = false;                       // every geometry reports resident
};

// Creates the geometry of `data` (consumed) and fills `hardwareData`. Returns false with a reason and leaves nothing
// behind on failure. `mdl` is the model's header file; `data` comes from prepareModel() on the same files.
bool finishModel(const MdlView& mdl, ModelData&& data, MaterialSource& materials, GeometryService& geometry,
                 StudioHardwareData* hardwareData, FinishResult* result, std::string* error);

// Releases the geometry (the service defers the actual free past the frames that may still draw it) and frees the HardwareModel `hardwareData` came from. Safe on a zeroed struct.
void unloadModel(StudioHardwareData* hardwareData);

// The object behind a published studiohwdata_t (null for an empty one).
HardwareModel* hardwareModelOf(StudioHardwareData* hardwareData);

}   // namespace sr
