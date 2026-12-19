// Deep observation of what the datacache hands out: a size and a 64-bit hash of the memory image behind a
// returned pointer, taken the way the engine reads it (docs/datacache-rewrite.md 5.1). A recorder stores the
// observation of every result; a replay observes the same result on another implementation and compares.
//
// Addresses that differ between two runs are never hashed: pointer members of virtualmodel_t's groups, the
// solids of a vcollide_t (their bytes are hashed through the caller's SolidHasher), and the fields of a
// studiohdr_t that hold a process address (kStudioHdrMasks, found by comparing two stock instances).
#pragma once
#include "gmod/studio_gmod.h"

#include <cstdint>
#include <cstring>

namespace g64dc {

struct Observation {
    bool present = false;    // the pointer was not null
    uint64_t size = 0;       // bytes (or elements) covered
    uint64_t hash = 0;       // FNV-1a over the covered bytes, masks excluded

    bool operator==(const Observation& o) const { return present == o.present && size == o.size && hash == o.hash; }
};

class Fnv {
public:
    void bytes(const void* data, size_t count) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < count; ++i) state_ = (state_ ^ p[i]) * 1099511628211ull;
    }
    template <class T>
    void value(const T& v) { bytes(&v, sizeof v); }
    uint64_t result() const { return state_; }

private:
    uint64_t state_ = 14695981039346656037ull;
};

// A range of a studiohdr_t that holds a process address or a per-instance value and is not compared.
struct Mask {
    size_t offset;
    size_t length;
};

// What the replay may ask the fake collision system about a solid, since the solids are the fake's objects.
using SolidHasher = uint64_t (*)(const void* solid);

struct DeepContext {
    SolidHasher solidHash = nullptr;
    const Mask* studioHdrMasks = nullptr;
    size_t studioHdrMaskCount = 0;
};

namespace deep {

constexpr uint64_t kMaxModelBytes = 256ull << 20;   // a .mdl is never larger; a bad length must not run away

inline Observation absent() { return Observation(); }

inline bool masked(const DeepContext& ctx, size_t offset) {
    for (size_t i = 0; i < ctx.studioHdrMaskCount; ++i)
        if (offset >= ctx.studioHdrMasks[i].offset && offset < ctx.studioHdrMasks[i].offset + ctx.studioHdrMasks[i].length)
            return true;
    return false;
}

// The bytes of a studiohdr_t block: `length` bytes of the (possibly padded) model, masks skipped.
inline Observation studioHdr(const DeepContext& ctx, const void* block) {
    if (!block) return absent();
    const ByteView head(block, hdr::Size);
    const uint64_t length = head.u32(hdr::Length);
    Observation o;
    o.present = true;
    o.size = (length >= hdr::Size && length <= kMaxModelBytes) ? length : hdr::Size;
    Fnv h;
    const uint8_t* p = static_cast<const uint8_t*>(block);
    for (uint64_t i = 0; i < o.size; ++i) {
        if (!masked(ctx, static_cast<size_t>(i))) h.value(p[i]);
    }
    o.hash = h.result();
    return o;
}

// A flattened vertexFileHeader_t: the header, then the vertexes and, when present, the tangents, as far as
// the flattened block uses them (numLODVertexes[0] vertexes; the allocation holds one more, never written).
inline Observation vertexData(const void* block) {
    if (!block) return absent();
    const ByteView head(block, vvd::HeaderSize);
    const uint64_t vertexes = head.u32(vvd::NumLodVertexes);
    const uint64_t start = head.u32(vvd::VertexDataStart);
    const uint64_t tangentStart = head.u32(vvd::TangentDataStart);
    Observation o;
    o.present = true;
    uint64_t end = start + vertexes * stride::Vertex;
    if (tangentStart != 0) end = tangentStart + vertexes * stride::Tangent;
    o.size = (start >= vvd::HeaderSize && end <= kMaxModelBytes) ? end : vvd::HeaderSize;
    o.hash = [&] { Fnv h; h.bytes(block, static_cast<size_t>(o.size)); return h.result(); }();
    return o;
}

inline Observation bytes(const void* block, uint64_t count) {
    if (!block) return absent();
    Observation o;
    o.present = true;
    o.size = count;
    Fnv h;
    h.bytes(block, static_cast<size_t>(count));
    o.hash = h.result();
    return o;
}

// The fields the fake studiorender sets (studiohwdata_t and the switch point and material count of each LOD).
struct LodImage {
    void* meshData;
    float switchPoint;
    int numMaterials;
};

inline Observation hardwareData(const void* block) {
    if (!block) return absent();
    const StudioHwDataImage* image = static_cast<const StudioHwDataImage*>(block);
    Observation o;
    o.present = true;
    Fnv h;
    h.value(image->rootLod);
    h.value(image->numLods);
    h.value(image->numStudioMeshes);
    if (image->numLods > 0 && image->numLods <= kMaxLods && image->lods) {
        const LodImage* lods = static_cast<const LodImage*>(image->lods);
        for (int i = 0; i < image->numLods; ++i) {
            h.value(lods[i].switchPoint);
            h.value(lods[i].numMaterials);
        }
    }
    o.size = static_cast<uint64_t>(image->numLods > 0 ? image->numLods : 0);
    o.hash = h.result();
    return o;
}

// vcollide_t: counts, the key values text, and the hash of each solid as the fake collision system defines it.
inline Observation vcollide(const DeepContext& ctx, const void* block) {
    if (!block) return absent();
    const VCollideImage* image = static_cast<const VCollideImage*>(block);
    Observation o;
    o.present = true;
    o.size = image->solidCount();
    Fnv h;
    h.value(image->solidCountAndPacked);
    h.value(image->descSize);
    for (unsigned i = 0; i < image->solidCount() && image->solids; ++i) {
        const uint64_t solid = (ctx.solidHash && image->solids[i]) ? ctx.solidHash(image->solids[i]) : 0;
        h.value(solid);
    }
    if (image->keyValues) h.bytes(image->keyValues, std::strlen(image->keyValues));
    o.hash = h.result();
    return o;
}

inline const UtlVectorImage& vectorAt(const uint8_t* base, size_t offset) {
    return *reinterpret_cast<const UtlVectorImage*>(base + offset);
}

inline void hashVector(Fnv& h, const UtlVectorImage& v, size_t elementSize) {
    h.value(v.size);
    if (v.size > 0 && v.elements) h.bytes(v.elements, static_cast<size_t>(v.size) * elementSize);
}

// virtualmodel_t: every vector element by element. Each group's cache pointer is an address and is skipped.
inline Observation virtualModel(const void* block) {
    if (!block) return absent();
    const uint8_t* base = static_cast<const uint8_t*>(block);
    Observation o;
    o.present = true;
    Fnv h;
    hashVector(h, vectorAt(base, virtualmodel::Sequences), virtualmodel::SequenceStride);
    hashVector(h, vectorAt(base, virtualmodel::Anims), virtualmodel::GenericStride);
    hashVector(h, vectorAt(base, virtualmodel::Attachments), virtualmodel::GenericStride);
    hashVector(h, vectorAt(base, virtualmodel::Poses), virtualmodel::GenericStride);
    const UtlVectorImage& groups = vectorAt(base, virtualmodel::Groups);
    h.value(groups.size);
    constexpr size_t kGroupVectors = 7;   // boneMap, masterBone, masterSeq, masterAnim, masterAttachment, masterPose, masterNode
    for (int i = 0; i < groups.size && groups.elements; ++i) {
        const uint8_t* group = static_cast<const uint8_t*>(groups.elements) + static_cast<size_t>(i) * virtualmodel::GroupStride;
        for (size_t v = 0; v < kGroupVectors; ++v)
            hashVector(h, vectorAt(group, sizeof(void*) + v * virtualmodel::VectorSize), sizeof(int));
    }
    hashVector(h, vectorAt(base, virtualmodel::Nodes), virtualmodel::GenericStride);
    hashVector(h, vectorAt(base, virtualmodel::IkLocks), virtualmodel::GenericStride);
    hashVector(h, vectorAt(base, virtualmodel::AutoplaySequences), virtualmodel::AutoplayStride);
    o.size = static_cast<uint64_t>(groups.size > 0 ? groups.size : 0);
    o.hash = h.result();
    return o;
}

}   // namespace deep
}   // namespace g64dc
