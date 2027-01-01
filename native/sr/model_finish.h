// Publishing a built model: resolving its materials, choosing the vertex format of each group, creating the geometry
// and filling the studiohwdata_t the engine holds (docs/studiorender-rewrite.md 3.3, 4.3).
//
// The engine and B2 own a StudioHardwareData of 0x18 bytes and read its first fields (root LOD, LOD count, and per LOD
// the switch point and the material arrays; docs/studiorender-rewrite.md 3.1). Everything below those fields is ours:
// StudioLodData::geometry points at a LodGeometry, and `lods` points into the HardwareModel that owns it, which is how
// unloadModel() finds its object again from nothing but the studiohwdata_t.
#pragma once
#include "a2_api.h"
#include "bone_pose.h"
#include "geometry_api.h"

#include <array>
#include <memory>
#include <string>

namespace sr {

struct DecalGeometry;
struct TriangleGeometry;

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
    uint32_t firstMeshVertex = 0;    // see GroupData
    int32_t colorMeshId = 0;         // the group's entry in the engine's colour meshes of a static prop (stock numbering, buildStockTree)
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
    std::vector<uint16_t> meshVertexMap;        // StudioMeshGroup::groupIndexToMeshIndex points here (see LodData)
    std::vector<int32_t> decalBoneRemap;        // StudioLodData::hwMorphDecalBoneRemap points here
};

// One mesh a body and a skin show in a LOD, as a draw asks for it, or the head of such a list: `of` and `lod` are then what it is for and
// `count` entries follow.
struct ShownMesh {
    struct Selection {
        int32_t body, skin;
        bool operator==(const Selection&) const = default;
    };
    union {
        void* material;      // the model's own, null when it has none
        Selection of;
    };
    union {
        uint32_t mesh;
        uint32_t count;
    };
    union {
        int16_t texture;     // of the .mdl, which an override by index goes by
        int16_t lod;
    };
    int16_t eye = -1;        // index into HardwareModel::eyes
};

#pragma warning(push)
#pragma warning(disable : 4324)   // padded by alignas: wanted, what every draw asks lies on one cache line
// The object behind a published studiohwdata_t. `lods` must stay the first member (see the file comment).
struct HardwareModel {
    std::array<StudioLodData, kMaxLods> lods{};
    std::array<LodGeometry, kMaxLods> lodGeometry{};
    // The stock mesh data tree the engine walks to count vertices (StudioLodData::meshData): per LOD, one entry per mesh
    // of the model, each pointing at its groups. Only numVertices, flags and numStrips are filled.
    std::array<std::vector<StudioMeshData>, kMaxLods> stockMeshes;
    std::array<std::vector<StudioMeshGroup>, kMaxLods> stockGroups;
    std::vector<EyeData> eyes;
    BodyTable body;
    // What every draw asks, on one cache line. The jobs read it too, so `lastUseFrame` is only written when it changes.
    alignas(64) int numBones = 0;
    int bodyValues = 0;                 // a body this much higher shows the same (BodyTable::distinctBodies); 0: none is known to
    uint32_t lodsWithGroups = 0;        // a bit per LOD
    bool hasEyes = false;
    uint64_t lastUseFrame = 0;          // game thread: the last frame that drew it, which the model outlives (draw_request.h)
    // Game thread: the meshes of every LOD, body and skin drawn so far in one piece (draw_request.cpp, shownMeshes). Only added to, so that a
    // place in it holds while a proxy draws the same model with another body.
    std::vector<ShownMesh> shown;
    std::vector<FlexRecord> flexRecords;
    std::vector<BonePalette> palettes;          // shared by every LOD's ranges
    std::vector<BonePose> bonePoses;            // per bone of the file; empty for a static prop (bone_pose.h)
    std::vector<float> boneReach, boneFlexReach;   // as ModelData's
    Vec3 meshLow{0, 0, 0}, meshHigh{-1, -1, -1};
    std::vector<void*> materials;               // per texture of the .mdl
    // The references the model holds on `materials`, as stock does from LoadModel to UnloadModel: `materialHolds` on each, one for
    // every LOD that is loaded (stock 0x1800633FC and 0x1800650F0). `materialSource` is null while it holds none.
    MaterialSource* materialSource = nullptr;
    int materialHolds = 0;
    std::vector<int32_t> materialFlags;
    std::vector<uint8_t> materialTranslucent;   // per texture: drawn in the translucent pass
    std::vector<uint8_t> materialNoDecal;       // per texture: decals skip meshes that use it
    std::shared_ptr<const DecalGeometry> decals;   // set when the model gets its first decal list (decals.h)
    std::shared_ptr<const TriangleGeometry> triangles;   // set by the model's first GetTriangles (triangles.h)
    // A copy of the .vtx LoadModel was given, which the decal and triangle builds read again later: the stock data cache
    // frees its own as soon as LoadModel returns (datacache.dll 0x18000B84E, after the decompression of an LZMA .vtx). The
    // asynchronous build makes it on a worker (model_build.h); finishModel() on its own leaves it empty.
    std::vector<uint8_t> optimizedData;
    GeometryService* service = nullptr;
    // Whether one of `materials` shows where the model is hidden (StudioRenderFront::staticPropDrawsPastDepth), as asked in that frame.
    uint64_t pastDepthFrame = UINT64_MAX;
    bool pastDepth = false;
    // What the proxies of `materials` are (StudioRenderFront::propProxies), as asked when RenderFront::proxyChanges had that value.
    uint32_t proxiesAt = 0;
    RenderFront::ProxyUse proxies = RenderFront::ProxyUse::None;
    // Held until the model is unloaded or freed. What keeps a pointer to the model past its unload (a decal list) holds this weakly
    // and asks it before every use.
    std::shared_ptr<const void> loaded = std::make_shared<const char>();

    explicit HardwareModel(GeometryService* geometryService) : service(geometryService) {}
    HardwareModel(const HardwareModel&) = delete;
    HardwareModel& operator=(const HardwareModel&) = delete;
    ~HardwareModel() {
        releaseMaterials();
        for (const LodGeometry& lod : lodGeometry)
            for (const GeometryHandle handle : lod.geometries) service->releaseGeometry(handle);
    }

    // Game thread. Takes `perMaterial` references on every material of the model.
    void holdMaterials(MaterialSource& source, int perMaterial);
    // Game thread. Gives them back, once: a model that holds none is left alone.
    void releaseMaterials();
};
#pragma warning(pop)

struct FinishResult {
    uint32_t headerFlagsToSet = 0;               // bits the materials add to studiohdr_t::flags (stock writes them at LoadModel)
    uint32_t geometries = 0;
    uint64_t vertexBytes = 0, indexBytes = 0;
    bool resident = false;                       // every geometry reports resident
};

// The steps finishModel() is made of. The asynchronous build (model_build.h) runs them in pieces: materials on the game
// thread a few at a time, geometry jobs on workers, publication on the game thread.

// How far the search for the material of one texture has come: one step per directory the model names.
struct TextureSearch {
    int directory = 0;
    int asked = 0;                       // how often the load of the directory's material was asked for
    MaterialInfo found;
};

// Resolves texture `texture` of the model (game thread) and adds the header flag bits it sets to `*headerFlags`. Waits for materials.
// `complain`: a texture without a material is reported, as stock does when it loads the model.
MaterialInfo resolveMaterial(const MdlView& mdl, MaterialSource& materials, int texture, uint32_t* headerFlags, bool complain = true);

// The same without waiting: false while a material the answer depends on is being loaded. The next call goes on from `*search`.
bool tryResolveMaterial(const MdlView& mdl, MaterialSource& materials, int texture, TextureSearch* search, MaterialInfo* info, uint32_t* headerFlags);

// The material resolveMaterial finds (game thread), with its load started and not waited for (MaterialSource::locateMaterial). The textures
// of a model have to be asked for in their order.
void* locateMaterial(const MdlView& mdl, MaterialSource& materials, int texture, bool complain);

// One vertex buffer of the model: the groups of one LOD that share a vertex format.
struct GeometryJob {
    int lod = 0;
    VertexFormat format = 0;
    std::vector<uint32_t> groups;        // indices into LodData::groups
};

// What a geometry job leaves for publication.
struct GeometryOutput {
    GeometryHandle handle = kNoGeometry;
    GeometryBlob blob;                   // bytes moved into the service; groups and ranges kept
    uint64_t vertexBytes = 0, indexBytes = 0;
    bool ok = false;
    std::string error;
};

// Groups the LODs' groups by the format their materials ask for. Reads only data and `infos` (one per texture), so any thread.
std::vector<GeometryJob> planGeometry(const MdlView& mdl, const ModelData& data, const std::vector<MaterialInfo>& infos);

// Packs and creates one geometry. Reads `data`, calls the service (any thread), writes only `*output`.
void runGeometryJob(const ModelData& data, const GeometryJob& job, GeometryService& geometry, GeometryOutput* output);

// Game thread. Fills `hardwareData` from the finished jobs (`outputs[i]` belongs to `jobs[i]`); the model takes its references on
// the materials of `infos`, which `materials` gave. `data` is consumed. On failure the geometry of every output is released and
// nothing is left behind, no reference either.
bool publishModel(const MdlView& mdl, ModelData&& data, const std::vector<MaterialInfo>& infos, const std::vector<GeometryJob>& jobs,
                  std::vector<GeometryOutput>&& outputs, MaterialSource& materials, GeometryService& geometry, StudioHardwareData* hardwareData,
                  FinishResult* result, std::string* error);

// Creates the geometry of `data` (consumed) and fills `hardwareData`. Returns false with a reason and leaves nothing
// behind on failure. `mdl` is the model's header file; `data` comes from prepareModel() on the same files.
bool finishModel(const MdlView& mdl, ModelData&& data, MaterialSource& materials, GeometryService& geometry,
                 StudioHardwareData* hardwareData, FinishResult* result, std::string* error);

// Releases the geometry (the service defers the actual free past the frames that may still draw it) and the references on the materials,
// and frees the HardwareModel `hardwareData` came from. Safe on a zeroed struct.
void unloadModel(StudioHardwareData* hardwareData);

// The object behind a published studiohwdata_t (null for an empty one).
HardwareModel* hardwareModelOf(StudioHardwareData* hardwareData);

}   // namespace sr
