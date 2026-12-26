// Layouts of the data GMod x64's studiorender.dll shares with its callers and with the model files.
//
// The SDK's studio.h cannot be used as it is: GMod x64 keeps the 32-bit on-disk strides of the .mdl structs
// (docs/gmod-studiorender.md 3.8), the SDK compiled for x64 does not. Every struct here is written out with
// fixed-width members, and each size and offset is asserted against the figure the stock DLL's code or an SDK
// compile gave (the comments name which). Nothing in this header holds a pointer to a file structure: the .mdl,
// .vvd and .vtx are read by offset (mdl_view.h).
#pragma once
#include <cstddef>
#include <cstdint>

namespace sr {

// ---------------------------------------------------------------------------------------------------------------
// Shared with callers: the SDK's x64 layout (an SDK compile and the stock DLL's copy sizes agree).

struct Vec3 { float x, y, z; };
struct Vec4 { float x, y, z, w; };
using Matrix3x4 = float[3][4];

struct StudioRenderConfig {
    float eyeShiftX, eyeShiftY, eyeShiftZ;
    float eyeSize;
    float eyeGlintPixelWidthLodThreshold;
    int32_t maxDecalsPerModel;
    int32_t drawEntities;   // 2 selects the bone debug draw, 3 the hitbox debug draw
    int32_t skin;
    int32_t fullbright;
    uint32_t flags;         // bEyeMove at bit 0 ... bWireframeDecals at bit 13
    int32_t reserved[4];
};
static_assert(sizeof(StudioRenderConfig) == 0x38, "UpdateConfig and GetCurrentConfig copy 0x38 bytes");
static_assert(offsetof(StudioRenderConfig, flags) == 0x24, "bit field dword");

enum ConfigFlag : uint32_t {
    kConfigFlex = 1u << 6,        // cleared by STUDIORENDER_DRAW_NO_FLEXES (stock 5BF30)
    kConfigEyes = 1u << 5,        // eyes are drawn
    kConfigWireframe = 1u << 7,   // set by STUDIORENDER_DRAW_WIREFRAME
    kConfigZBufferedWireframe = 1u << 10,
};

enum DrawFlag : int32_t {
    kDrawOpaqueOnly = 0x01,
    kDrawTranslucentOnly = 0x02,
    kDrawNoFlexes = 0x04,
    kDrawStaticLighting = 0x08,
    kDrawAccurateTime = 0x10,
    kDrawNoShadows = 0x20,
    kDrawGetPerfStats = 0x40,
    kDrawWireframe = 0x80,
    kDrawItemBlink = 0x100,
    kDrawShadowDepthTexture = 0x200,
    kDrawSsaoDepthTexture = 0x1000,
    kDrawGenerateStats = 0x8000,
};

// LOD request values of DrawModelInfo::lod
constexpr int32_t kLodComputed = -1;
constexpr int32_t kLodShadow = -2;   // USESHADOWLOD: the last LOD

struct LightDesc {
    int32_t type;
    Vec3 color;
    Vec3 position;
    Vec3 direction;
    float range, falloff, attenuation0, attenuation1, attenuation2;
    float theta, phi, thetaDot, phiDot;
    uint32_t flags;
    float oneOverThetaDotMinusPhiDot;
    float range2;
};
static_assert(sizeof(LightDesc) == 0x58, "stride of SetLocalLights (stock 64EA0)");
static_assert(offsetof(LightDesc, direction) == 0x1C && offsetof(LightDesc, range) == 0x28 &&
              offsetof(LightDesc, flags) == 0x4C, "SDK x64 compile");

struct ColorMeshInfo {
    void* mesh;
    void* pooledVertexAllocator;
    int32_t vertexOffsetInBytes;
    int32_t vertexCount;
    void* lightmap;
    void* lightmapData;
};
static_assert(sizeof(ColorMeshInfo) == 0x28, "SDK x64 compile");

constexpr int kMaxLocalLights = 4;
constexpr int kAmbientCubeSides = 6;

struct DrawModelInfo {
    void* studioHdr;                    // 0x00
    void* hardwareData;                 // 0x08  studiohwdata_t*
    void* decals;                       // 0x10  StudioDecalHandle_t
    int32_t skin;                       // 0x18
    int32_t body;                       // 0x1C
    int32_t hitboxSet;                  // 0x20
    void* clientEntity;                 // 0x28
    int32_t lod;                        // 0x30  written back by DrawModel
    ColorMeshInfo* colorMeshes;         // 0x38
    uint8_t staticLighting;             // 0x40
    Vec3 ambientCube[kAmbientCubeSides];     // 0x44
    int32_t localLightCount;            // 0x8C
    LightDesc localLights[kMaxLocalLights];  // 0x90
};
static_assert(sizeof(DrawModelInfo) == 0x1F0, "stock queue copy 3 x 0x80 + 0x70 (610F0)");
static_assert(offsetof(DrawModelInfo, hardwareData) == 0x08 && offsetof(DrawModelInfo, decals) == 0x10 &&
              offsetof(DrawModelInfo, skin) == 0x18 && offsetof(DrawModelInfo, clientEntity) == 0x28 &&
              offsetof(DrawModelInfo, lod) == 0x30 && offsetof(DrawModelInfo, colorMeshes) == 0x38 &&
              offsetof(DrawModelInfo, staticLighting) == 0x40 && offsetof(DrawModelInfo, ambientCube) == 0x44 &&
              offsetof(DrawModelInfo, localLightCount) == 0x8C && offsetof(DrawModelInfo, localLights) == 0x90,
              "SDK x64 compile and the field uses in 610F0 / 13FD0");

constexpr int kMaxResultMaterials = 8;

struct DrawModelResults {
    int32_t actualTriCount;
    int32_t textureMemoryBytes;
    int32_t numHardwareBones;
    int32_t numBatches;
    int32_t numMaterials;
    int32_t lodUsed;
    int32_t lodMetricBits;       // a float, stored as raw bits (the SDK declares it int)
    int32_t padding0;
    uint64_t renderTime;         // CFastTimer
    void* materials[kMaxResultMaterials];
    int32_t materialCount;
    int32_t padding1;
    void** materialElements;     // the CUtlVector's debugger view pointer
};
static_assert(sizeof(DrawModelResults) == 0x78, "SDK x64 compile");
static_assert(offsetof(DrawModelResults, lodUsed) == 0x14 && offsetof(DrawModelResults, renderTime) == 0x20 &&
              offsetof(DrawModelResults, materials) == 0x28 && offsetof(DrawModelResults, materialCount) == 0x68,
              "the count of m_Materials is at 0x68 (GetPerfStats zeroes it, stock 62888)");

struct ModelArrayInstance { Matrix3x4 modelToWorld; };
static_assert(sizeof(ModelArrayInstance) == 0x30, "one matrix3x4");

// The SDK's Ray_t is not read by this DLL's interface layer; the recording shim carries it as raw bytes.
constexpr size_t kRayBytes = 80;

// ---------------------------------------------------------------------------------------------------------------
// studiohwdata_t and its children (identical to the SDK x64 layout; the engine reads only the parts named in
// docs/studiorender-rewrite.md 3.1).

struct StudioHardwareData;
struct StudioLodData;
struct StudioMeshData;
struct StudioMeshGroup;

struct StudioMeshGroup {
    void* mesh;                     // 0x00  IMesh*
    int32_t numStrips;              // 0x08
    int32_t flags;                  // 0x0C  1 flexed, 2 hardware skinned, 4 delta flexed
    void* stripData;                // 0x10  StripHeader_t*
    uint16_t* groupIndexToMeshIndex;// 0x18
    int32_t numVertices;            // 0x20
    int32_t padding0;
    int32_t* uniqueTris;            // 0x28
    uint16_t* indices;              // 0x30
    bool meshNeedsRestore;          // 0x38
    uint8_t padding1;
    int16_t colorMeshId;            // 0x3A
    int32_t padding2;
    void* morph;                    // 0x40  IMorph*
};
static_assert(sizeof(StudioMeshGroup) == 0x48 && offsetof(StudioMeshGroup, flags) == 0x0C &&
              offsetof(StudioMeshGroup, colorMeshId) == 0x3A && offsetof(StudioMeshGroup, morph) == 0x40,
              "group loop 121A0 (stride 0x48, flags at 0xC, colour mesh id at 0x3A)");

enum MeshGroupFlag : int32_t {
    kGroupFlexed = 1,
    kGroupHardwareSkinned = 2,
    kGroupDeltaFlexed = 4,
};

struct StudioMeshData {
    int32_t numGroups;
    int32_t padding;
    StudioMeshGroup* groups;
};
static_assert(sizeof(StudioMeshData) == 0x10, "read with stride 0x10 in 121A0");

struct StudioLodData {
    StudioMeshData* meshData;       // 0x00  engine.dll 110540 and 10B330 walk it (numStudioMeshes entries, groups at stride 0x48) and sum numVertices; our draw data is in HardwareModel
    float switchPoint;              // 0x08
    int32_t numMaterials;           // 0x0C
    void** materials;               // 0x10  IMaterial**
    int32_t* materialFlags;         // 0x18
    void* hwMorphDecalBoneRemap;    // 0x20
    int32_t decalBoneCount;         // 0x28
    int32_t padding;
};
static_assert(sizeof(StudioLodData) == 0x30 && offsetof(StudioLodData, switchPoint) == 0x08 &&
              offsetof(StudioLodData, materials) == 0x10 && offsetof(StudioLodData, hwMorphDecalBoneRemap) == 0x20,
              "GetLODSwitchValue reads lod * 0x30 + 8 (623C0)");

struct StudioHardwareData {
    int32_t rootLod;                // 0x00
    int32_t numLods;                // 0x04
    StudioLodData* lods;            // 0x08
    int32_t numStudioMeshes;        // 0x10
    int32_t padding;
};
static_assert(sizeof(StudioHardwareData) == 0x18 && offsetof(StudioHardwareData, lods) == 0x08, "SDK x64 compile");

// ---------------------------------------------------------------------------------------------------------------
// .mdl: the on-disk (32-bit) layout. Pointer members of the SDK structs are 4-byte slots here, as in GMod x64.

constexpr uint32_t kMdlId = 0x54534449;        // "IDST"
constexpr uint32_t kVvdId = 0x56534449;        // "IDSV"
constexpr uint32_t kVvdThinId = 0x56434449;    // "IDCV": vertex data compressed in memory, refused by stock
constexpr int32_t kVvdVersion = 4;
constexpr int32_t kVtxVersion = 7;
constexpr int32_t kLastShortVtxVersion = 48;   // of the .mdl: a later one may have the long strip groups and strips
constexpr int64_t kVtxTopologyBytes = 8;       // what the long ones have more: a count and an offset nothing reads
constexpr int kMaxLods = 8;                    // MAX_NUM_LODS
constexpr int kMaxBonesPerVertex = 3;

struct MdlHeader {
    int32_t id, version, checksum;
    char name[64];
    int32_t length;
    Vec3 eyePosition, illumPosition, hullMin, hullMax, viewBbMin, viewBbMax;
    int32_t flags;
    int32_t numBones, boneIndex;
    int32_t numBoneControllers, boneControllerIndex;
    int32_t numHitboxSets, hitboxSetIndex;
    int32_t numLocalAnim, localAnimIndex;
    int32_t numLocalSeq, localSeqIndex;
    int32_t activityListVersion, eventsIndexed;
    int32_t numTextures, textureIndex;
    int32_t numCdTextures, cdTextureIndex;
    int32_t numSkinRef, numSkinFamilies, skinIndex;
    int32_t numBodyParts, bodyPartIndex;
    int32_t numLocalAttachments, localAttachmentIndex;
    int32_t numLocalNodes, localNodeIndex, localNodeNameIndex;
    int32_t numFlexDesc, flexDescIndex;
    int32_t numFlexControllers, flexControllerIndex;
    int32_t numFlexRules, flexRuleIndex;
    int32_t numIkChains, ikChainIndex;
    int32_t numMouths, mouthIndex;
    int32_t numLocalPoseParameters, localPoseParamIndex;
    int32_t surfacePropIndex;
    int32_t keyValueIndex, keyValueSize;
    int32_t numLocalIkAutoplayLocks, localIkAutoplayLockIndex;
    float mass;
    int32_t contents;
    int32_t numIncludeModels, includeModelIndex;
    uint32_t virtualModel;          // 32-bit slot
    int32_t animBlockNameIndex, numAnimBlocks, animBlockIndex;
    uint32_t animBlockModel;        // 32-bit slot
    int32_t boneTableByNameIndex;
    uint32_t vertexBase, indexBase; // 32-bit slots
    uint8_t constDirectionalLightDot, rootLod, numAllowedRootLods, unused0;
    int32_t unused4;
    int32_t numFlexControllerUi, flexControllerUiIndex;
    float vertAnimFixedPointScale;
    int32_t unused3;
    int32_t studioHdr2Index;
};
static_assert(offsetof(MdlHeader, length) == 0x4C, "");
static_assert(offsetof(MdlHeader, numBones) == 0x9C, "stock: numbones 0x9C");
static_assert(offsetof(MdlHeader, numTextures) == 0xCC, "stock: numtextures 0xCC (GetMaterialList 623E0)");
static_assert(offsetof(MdlHeader, numSkinRef) == 0xDC && offsetof(MdlHeader, numSkinFamilies) == 0xE0 &&
              offsetof(MdlHeader, skinIndex) == 0xE4, "stock: numskinfamilies 0xE0, skinindex 0xE4");
static_assert(offsetof(MdlHeader, numBodyParts) == 0xE8 && offsetof(MdlHeader, bodyPartIndex) == 0xEC,
              "stock: numbodyparts 0xE8, bodypartindex 0xEC");
static_assert(offsetof(MdlHeader, numFlexDesc) == 0x104, "stock: numflexdesc 0x104");
static_assert(offsetof(MdlHeader, studioHdr2Index) == 0x190, "stock: studiohdr2index 0x190 (5C04C), SDK x64 has 0x1A8");

struct MdlBodyPart {
    int32_t nameIndex;
    int32_t numModels;
    int32_t base;
    int32_t modelIndex;
};
static_assert(sizeof(MdlBodyPart) == 0x10, "bodypart entries are 0x10 bytes with base +8, nummodels +4, modelindex +0xC (04570)");
static_assert(offsetof(MdlBodyPart, base) == 8 && offsetof(MdlBodyPart, modelIndex) == 0xC, "");

struct MdlModel {
    char name[64];
    int32_t type;
    float boundingRadius;
    int32_t numMeshes, meshIndex;           // 0x48, 0x4C
    int32_t numVertices, vertexIndex, tangentsIndex;
    int32_t numAttachments, attachmentIndex;
    int32_t numEyeballs, eyeballIndex;      // 0x64, 0x68
    uint32_t vertexDataSlots[2];            // two 32-bit pointer slots
    int32_t unused[8];
};
static_assert(sizeof(MdlModel) == 0x94, "stock: imul 0x94 (45D4)");
static_assert(offsetof(MdlModel, numMeshes) == 0x48 && offsetof(MdlModel, meshIndex) == 0x4C &&
              offsetof(MdlModel, numEyeballs) == 0x64 && offsetof(MdlModel, eyeballIndex) == 0x68, "stock 3.8");

constexpr uint32_t kStudioFlexesConverted = 0x00004000;          // vertex animations are int16 fixed point instead of float16 (studiohdr_t::flags)
constexpr uint32_t kStudioVertAnimFixedPointScale = 0x00200000;  // the header carries its own fixed-point scale
constexpr float kDefaultVertAnimScale = 1.0f / 4096.0f;
constexpr int kVertAnimWrinkleType = 1;                          // mstudioflex_t::vertanimtype of a flex with wrinkle deltas

constexpr int32_t kMeshMaterialEyes = 1;   // mstudiomesh_t::materialtype of an eyeball mesh; materialparam is then the eyeball index

struct MdlMesh {
    int32_t material;               // 0x00  skin-ref slot
    int32_t modelIndex;             // 0x04  offset back to the model (negative)
    int32_t numVertices;            // 0x08
    int32_t vertexOffset;           // 0x0C  into the model's vertices
    int32_t numFlexes, flexIndex;   // 0x10, 0x14
    int32_t materialType;           // 0x18  1 = eyes
    int32_t materialParam;          // 0x1C
    int32_t meshId;                 // 0x20
    Vec3 center;                    // 0x24
    uint32_t vertexDataSlot;        // 0x30  32-bit pointer slot
    int32_t numLodVertexes[kMaxLods];   // 0x34
    int32_t unused[8];
};
static_assert(sizeof(MdlMesh) == 0x74, "stock: loop step 0x74 (121A0)");
static_assert(offsetof(MdlMesh, materialType) == 0x18 && offsetof(MdlMesh, meshId) == 0x20, "stock 3.8");

struct MdlEyeball {
    int32_t nameIndex, bone;
    Vec3 org;
    float zOffset, radius;
    Vec3 up, forward;
    int32_t texture, unused1;
    float irisScale;
    int32_t unused2;
    int32_t upperFlexDesc[3], lowerFlexDesc[3];
    float upperTarget[3], lowerTarget[3];
    int32_t upperLidFlexDesc, lowerLidFlexDesc;
    int32_t unused[4];
    uint8_t nonFacs, unused3[3];
    int32_t unused5[7];
};
static_assert(sizeof(MdlEyeball) == 0xAC, "stock: imul 0xAC (13EBE)");

struct MdlTexture {
    int32_t nameIndex, flags, used, unused1;
    uint32_t materialSlot, clientMaterialSlot;     // 32-bit pointer slots
    int32_t unused[10];
};
static_assert(sizeof(MdlTexture) == 0x40, "file stride; the SDK x64 compile has 0x48");

struct MdlFlex {
    int32_t flexDesc;
    float target0, target1, target2, target3;
    int32_t numVerts, vertIndex;
    int32_t flexPair;
    uint8_t vertAnimType, unusedChar[3];
    int32_t unused[6];
};
static_assert(sizeof(MdlFlex) == 0x3C, "SDK compile");

constexpr size_t kMdlVertAnimBytes = 16;
constexpr size_t kMdlVertAnimWrinkleBytes = 18;
constexpr size_t kMdlFlexRuleBytes = 12;
constexpr size_t kMdlFlexOpBytes = 8;

// ---------------------------------------------------------------------------------------------------------------
// .vvd

struct VvdHeader {
    int32_t id, version, checksum;
    int32_t numLods;
    int32_t numLodVertexes[kMaxLods];
    int32_t numFixups, fixupTableStart, vertexDataStart, tangentDataStart;
};
static_assert(sizeof(VvdHeader) == 64 && offsetof(VvdHeader, numFixups) == 48 &&
              offsetof(VvdHeader, vertexDataStart) == 56, "SDK compile");

struct VvdFixup {
    int32_t lod, sourceVertexId, numVertexes;
};
static_assert(sizeof(VvdFixup) == 12, "");

struct VvdVertex {
    float weight[kMaxBonesPerVertex];
    int8_t bone[kMaxBonesPerVertex];
    uint8_t numBones;
    Vec3 position, normal;
    float u, v;
};
static_assert(sizeof(VvdVertex) == 48, "NOTE in studio.h: exactly 48 bytes");

constexpr size_t kVvdTangentBytes = sizeof(Vec4);

// ---------------------------------------------------------------------------------------------------------------
// .vtx (packed, no padding). Names and sizes of optimize.h; sizes from an SDK compile.

#pragma pack(push, 1)
struct VtxBoneStateChange { int32_t hardwareId, newBoneId; };
struct VtxIndex { uint16_t value; };    // a strip group's indices start at any byte offset
struct VtxVertex {
    uint8_t boneWeightIndex[kMaxBonesPerVertex];
    uint8_t numBones;
    uint16_t origMeshVertId;
    int8_t boneId[kMaxBonesPerVertex];
};
struct VtxStrip {
    int32_t numIndices, indexOffset;
    int32_t numVerts, vertOffset;
    int16_t numBones;
    uint8_t flags;                  // 1 trilist, 2 tristrip
    int32_t numBoneStateChanges, boneStateChangeOffset;
};
struct VtxStripGroup {
    int32_t numVerts, vertOffset;
    int32_t numIndices, indexOffset;
    int32_t numStrips, stripOffset;
    uint8_t flags;
};
struct VtxMesh { int32_t numStripGroups, stripGroupOffset; uint8_t flags; };
struct VtxModelLod { int32_t numMeshes, meshOffset; float switchPoint; };
struct VtxModel { int32_t numLods, lodOffset; };
struct VtxBodyPart { int32_t numModels, modelOffset; };
struct VtxMaterialReplacement { int16_t materialId; int32_t nameOffset; };
struct VtxMaterialReplacementList { int32_t numReplacements, replacementOffset; };
struct VtxHeader {
    int32_t version, vertCacheSize;
    uint16_t maxBonesPerStrip, maxBonesPerTri;
    int32_t maxBonesPerVert, checksum, numLods, materialReplacementListOffset;
    int32_t numBodyParts, bodyPartOffset;
};
#pragma pack(pop)

static_assert(sizeof(VtxStrip) == 0x1B, "stock strip stride 0x1B (11400)");
static_assert(offsetof(VtxStrip, numBones) == 0x10 && offsetof(VtxStrip, flags) == 0x12 &&
              offsetof(VtxStrip, numBoneStateChanges) == 0x13 && offsetof(VtxStrip, boneStateChangeOffset) == 0x17,
              "stock: numBones short at +0x10, flags +0x12, state changes +0x13 / +0x17");
static_assert(sizeof(VtxBoneStateChange) == 8, "bone state entries are 8 bytes");
static_assert(sizeof(VtxVertex) == 9 && sizeof(VtxStripGroup) == 25 && sizeof(VtxMesh) == 9 &&
              sizeof(VtxModelLod) == 12 && sizeof(VtxModel) == 8 && sizeof(VtxBodyPart) == 8 &&
              sizeof(VtxMaterialReplacement) == 6 && sizeof(VtxMaterialReplacementList) == 8 &&
              sizeof(VtxHeader) == 36 && sizeof(VtxIndex) == 2 && alignof(VtxIndex) == 1, "SDK compile of optimize.h");

enum VtxStripFlag : uint8_t { kStripTriList = 1, kStripTriStrip = 2 };
enum VtxStripGroupFlag : uint8_t { kStripGroupFlexed = 1, kStripGroupHardwareSkinned = 2, kStripGroupDeltaFlexed = 4 };

}   // namespace sr
