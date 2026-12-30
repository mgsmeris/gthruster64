// Layouts of the model data the engine reads by offset: studiohdr_t and the strides of the tables it indexes,
// vertexFileHeader_t, the .vtx header, the .phy header and the images of virtualmodel_t and the vcollide entry.
//
// GMod x64 keeps the 32-bit on-disk layout of a .mdl: every offset below is the 32-bit SDK's (studio.h), the
// pointer members of studiohdr_t keep their 4-byte slots, and the strides are those of the 32-bit structs.
// Nothing here is a C++ struct with pointer members: the data is read through named offsets so a build with
// 8-byte pointers cannot shift a field. Evidence for every number: docs/datacache-rewrite.md section 9
// (stock validator FUN_180015c50 strides and offsets, stock memory compared with the files, SDK studio.h).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace g64dc {

constexpr uint32_t kStudioId = 0x54534449;        // 'IDST'
constexpr uint32_t kVertexFileId = 0x56534449;    // 'IDSV'
constexpr int kStudioVersion = 48;
constexpr int kVertexFileVersion = 4;
constexpr int kVtxVersion = 7;
constexpr int kMaxLods = 8;

// studiohdr_t field offsets (bytes).
namespace hdr {
constexpr size_t Id = 0, Version = 4, Checksum = 8, Name = 12, NameSize = 64, Length = 76;
constexpr size_t Flags = 152, NumBones = 156, BoneIndex = 160, NumBoneControllers = 164, BoneControllerIndex = 168;
constexpr size_t NumHitboxSets = 172, HitboxSetIndex = 176, NumLocalAnim = 180, LocalAnimIndex = 184;
constexpr size_t NumLocalSeq = 188, LocalSeqIndex = 192, NumTextures = 204, TextureIndex = 208;
constexpr size_t NumCdTextures = 212, CdTextureIndex = 216, NumSkinRef = 220, NumSkinFamilies = 224, SkinIndex = 228;
constexpr size_t NumBodyParts = 232, BodyPartIndex = 236, NumLocalAttachments = 240, LocalAttachmentIndex = 244;
constexpr size_t NumLocalNodes = 248, LocalNodeIndex = 252, LocalNodeNameIndex = 256;
constexpr size_t NumFlexDesc = 260, FlexDescIndex = 264, NumFlexControllers = 268, FlexControllerIndex = 272;
constexpr size_t NumFlexRules = 276, FlexRuleIndex = 280, NumIkChains = 284, IkChainIndex = 288;
constexpr size_t NumMouths = 292, MouthIndex = 296, NumLocalPoseParams = 300, LocalPoseParamIndex = 304;
constexpr size_t SurfacePropIndex = 308, KeyValueIndex = 312, KeyValueSize = 316;
constexpr size_t NumIkAutoplayLocks = 320, IkAutoplayLockIndex = 324, Mass = 328, Contents = 332;
constexpr size_t NumIncludeModels = 336, IncludeModelIndex = 340, VirtualModel = 344;
constexpr size_t AnimBlockNameIndex = 348, NumAnimBlocks = 352, AnimBlockIndex = 356, AnimBlockModel = 360;
constexpr size_t BoneTableByNameIndex = 364, VertexBase = 368, IndexBase = 372;
constexpr size_t ConstantDirectionalLightDot = 376, RootLod = 377, NumAllowedRootLods = 378;
constexpr size_t Unused4 = 380, NumFlexControllerUi = 384, FlexControllerUiIndex = 388, VertAnimFixedPointScale = 392;
constexpr size_t Studiohdr2Index = 400, Size = 404;
}   // namespace hdr

// Strides of the tables studiohdr_t points to. The first group is read straight from the stock validator.
namespace stride {
constexpr size_t Bone = 0xD8, BoneController = 0x38, HitboxSet = 0x0C, LocalAnim = 0x64, LocalSeq = 0xD4;
constexpr size_t Texture = 0x40, BodyPart = 0x10, Attachment = 0x5C, FlexDesc = 4, FlexController = 0x14;
constexpr size_t FlexRule = 0x0C, IkChain = 0x10, Mouth = 0x14, PoseParam = 0x14, IkAutoplayLock = 0x20;
constexpr size_t IncludeModel = 8, AnimBlock = 8, SeqEvent = 0x50, SeqAutoLayer = 0x18, SeqIkLock = 0x20;
constexpr size_t Model = 0x94, Mesh = 0x74, Flex = 0x3C, SkinRef = 2;
constexpr size_t Vertex = 48, Tangent = 16, VertexFixup = 12;
}   // namespace stride

// Fields inside the tables that the datacache itself touches.
namespace field {
constexpr size_t FlexControllerLocalToGlobal = 8;   // set to -1 by the stock loader
constexpr size_t AnimBlockDataStart = 0, AnimBlockDataEnd = 4;
constexpr size_t IncludeModelName = 4;   // offset of the name, relative to the entry
constexpr size_t BodyPartNumModels = 4, BodyPartModelIndex = 12;
constexpr size_t ModelNumMeshes = 72, ModelMeshIndex = 76;
constexpr size_t MeshNumFlexes = 16, MeshFlexIndex = 20;
constexpr size_t FlexNumVerts = 20, FlexVertIndex = 24, FlexVertAnimType = 32;
constexpr size_t VertAnimSize = 16, VertAnimWrinkleSize = 18, VertAnimDeltas = 4;   // six shorts after index, speed, side
constexpr uint8_t kVertAnimNormal = 0;
}   // namespace field

// studiohdr2_t: 256 bytes at studiohdr2index. The stock loader appends an empty one to a model without it.
namespace hdr2 {
constexpr size_t MaxEyeDeflection = 12, NameIndex = 20, BoneFlexDriverCount = 24, BoneFlexDriverIndex = 28;
constexpr size_t CacheHandle = 0x20;   // GMod: the stock loader stores the MDLHandle_t here as a 64-bit value
constexpr size_t Size = 256;
constexpr uint32_t kDefaultMaxEyeDeflectionBits = 0x3F5DB22D;   // 0.8660254f, cos(30 degrees)
}   // namespace hdr2

constexpr uint32_t kFlagVertAnimFixedPointScale = 0x00200000;
constexpr uint32_t kFlagFlexesConverted = 0x00004000;   // set by the stock loader on a model it converted

// vertexFileHeader_t (the .vvd header, 64 bytes).
namespace vvd {
constexpr size_t Id = 0, Version = 4, Checksum = 8, NumLods = 12, NumLodVertexes = 16;
constexpr size_t NumFixups = 48, FixupTableStart = 52, VertexDataStart = 56, TangentDataStart = 60, HeaderSize = 64;
}   // namespace vvd

// OptimizedModel::FileHeader_t (the .vtx header; the stock verifier reads its first 0x24 bytes).
namespace vtx {
constexpr size_t Version = 0, MaxBonesPerStrip = 8, MaxBonesPerTri = 10, MaxBonesPerVert = 12, Checksum = 16;
constexpr size_t NumLods = 20, NumBodyParts = 28, BodyPartOffset = 32, VerifySize = 0x24;
}   // namespace vtx

// The .phy header: four ints, then solidCount blocks of (int size, bytes), then the key values text. The bytes of a block start
// with 'VPHY' and a 16 bit version in the files the physics module reads today; the stock loader looks at the first block's.
namespace phy {
constexpr size_t HeaderSize = 0, Id = 4, SolidCount = 8, Checksum = 12, Size = 16;
constexpr size_t SolidBytes = 4, SolidVersion = 8;   // of a block, from its size field
constexpr uint32_t kSolidId = 0x59485056;            // 'VPHY'
constexpr uint16_t kSolidVersion = 0x100;
constexpr int kMaxSolids = 10240;                    // the stock loader refuses a file that names more
}

// virtualmodel_t as GMod x64 allocates it: 0x110 bytes, a mutex and eight CUtlVectors (0x20 bytes each:
// pointer, allocation count, grow size, size, element pointer). Stock allocation and zero-initialisation read
// in DED0; the order of the vectors is the SDK's class, the group stride is read from the stock call.
namespace virtualmodel {
constexpr size_t Size = 0x110, Mutex = 0x00;
constexpr size_t Sequences = 0x10, Anims = 0x30, Attachments = 0x50, Poses = 0x70, Groups = 0x90;
constexpr size_t Nodes = 0xB0, IkLocks = 0xD0, AutoplaySequences = 0xF0;
constexpr size_t VectorSize = 0x20;
constexpr size_t SequenceStride = 16, GenericStride = 8, GroupStride = 0xE8, AutoplayStride = 2;
}   // namespace virtualmodel

// CUtlVector as the x64 build lays it out.
struct UtlVectorImage {
    void* elements;       // CUtlMemory::m_pMemory
    int allocationCount;
    int growSize;
    int size;
    int pad;
    void* elementsCopy;   // CUtlVector::m_pElements, the debugger alias of the memory pointer
};
static_assert(sizeof(UtlVectorImage) == virtualmodel::VectorSize, "CUtlVector is 0x20 bytes on x64");

// vcollide_t as the stock entry stores it (entry + 8): a packed count and size, then two pointers.
struct VCollideImage {
    uint16_t solidCountAndPacked;   // low 15 bits: solid count, bit 15: isPacked
    uint16_t descSize;
    uint32_t pad;
    void** solids;
    char* keyValues;
    unsigned solidCount() const { return solidCountAndPacked & 0x7FFFu; }
    bool packed() const { return (solidCountAndPacked & 0x8000u) != 0; }
};
static_assert(sizeof(VCollideImage) == 24 && offsetof(VCollideImage, solids) == 8, "vcollide_t layout");

// studiohwdata_t as the SDK declares it for x64 (istudiorender.h, studio.h): what the fake studiorender fills.
struct StudioHwDataImage {
    int rootLod;
    int numLods;
    void* lods;           // studioloddata_t*, first field is a mesh pointer; m_SwitchPoint follows at +8
    int numStudioMeshes;
    int pad;
};
static_assert(sizeof(StudioHwDataImage) == 24, "studiohwdata_t layout");

// Reads 32-bit little-endian fields of a header by offset, within a known length.
class ByteView {
public:
    ByteView(const void* data, size_t size) : data_(static_cast<const uint8_t*>(data)), size_(size) {}
    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    bool contains(size_t offset, size_t length) const { return offset <= size_ && length <= size_ - offset; }
    int32_t i32(size_t offset) const {
        int32_t value = 0;
        if (contains(offset, 4)) std::memcpy(&value, data_ + offset, 4);
        return value;
    }
    uint32_t u32(size_t offset) const { return static_cast<uint32_t>(i32(offset)); }
    uint8_t u8(size_t offset) const { return contains(offset, 1) ? data_[offset] : 0; }

private:
    const uint8_t* data_;
    size_t size_;
};

}   // namespace g64dc
