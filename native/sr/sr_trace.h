// What the studiorender recording shim writes and the replay reads: trace constants, the recorder, and the few
// helpers both sides share so they cannot disagree on a field's meaning.
//
// The container is the conformance harness' (conform/trace.h): records of tagged fields, ordered by the sequence number
// taken before the call is forwarded. A record's code is slot | (interface << 8). Which fields a slot has, in which
// order, is written down once, in the table at the top of sr_proxy.h; sr_replay.h reads the same order.
#pragma once
#include "conform/trace.h"
#include "gmod/istudiorender_gmod.h"
#include "mdl_view.h"

#include <algorithm>
#include <bit>
#include <mutex>
#include <string>
#include <unordered_set>

namespace sr {

constexpr char kTraceMagic[] = "GTSRTRC1";

enum Iface : uint16_t {
    kIfaceStudioRender = 0,     // VStudioRender025, 53 slots
    kIfaceDataCache = 1,        // VStudioDataCache005, 7 slots
};

constexpr uint16_t traceCode(Iface iface, int slot) { return static_cast<uint16_t>(slot | (iface << 8)); }

// IStudioDataCache slots (IAppSystem 0-4, then the two methods).
constexpr int kDataCacheSlotCount = 7;
constexpr int kDataCacheVerifyHeaders = 5;
constexpr int kDataCacheCacheVertexData = 6;

inline const char* traceCodeName(uint16_t code) {
    static const char* const dataCache[kDataCacheSlotCount] = {
        "dc.Connect", "dc.Disconnect", "dc.QueryInterface", "dc.Init", "dc.Shutdown", "dc.VerifyHeaders", "dc.CacheVertexData" };
    const int slot = code & 0xFF;
    if ((code >> 8) == kIfaceDataCache) return slot < kDataCacheSlotCount ? dataCache[slot] : "dc.?";
    return slotName(slot);
}

// Sizes of the blocks the callers hand over by pointer, in bytes.
constexpr size_t kVec3Bytes = sizeof(Vec3);
constexpr size_t kAmbientCubeVec3Bytes = kAmbientCubeSides * sizeof(Vec3);
constexpr size_t kAmbientCubeVec4Bytes = kAmbientCubeSides * sizeof(Vec4);
constexpr size_t kMatrix3x4Bytes = sizeof(Matrix3x4);
constexpr size_t kFlashlightStateBytes = 0x98;                 // docs/materialsystem-rewrite.md 7.3
constexpr size_t kResultsPrefixBytes = 0x20;                   // counts, LOD and metric of DrawModelResults, before the timer
constexpr int kMaxTracedLocalLights = 16;
constexpr int kMaxTracedArrayCount = 4096;
constexpr int kMaxTracedMaterials = 1024;
constexpr int kMaxTracedLods = kMaxLods;

inline uint32_t floatBits(float value) { return std::bit_cast<uint32_t>(value); }
inline float bitsToFloat(uint64_t bits) { return std::bit_cast<float>(static_cast<uint32_t>(bits)); }

// Counts the caller's arrays are sized by, read from the model header. Null-safe: callers pass null headers.
inline int headerBoneCount(const void* studioHdr) {
    return studioHdr ? static_cast<const MdlHeader*>(studioHdr)->numBones : 0;
}
inline int headerFlexCount(const void* studioHdr) {
    return studioHdr ? static_cast<const MdlHeader*>(studioHdr)->numFlexDesc : 0;
}

// A DrawModelInfo with the pointer members zeroed: those are written as handles beside it, and everything else
// (skin, body, LOD, ambient cube, lights) compares by value.
inline std::string scrubbedInfo(const DrawModelInfo& info) {
    DrawModelInfo copy = info;
    copy.studioHdr = nullptr;
    copy.hardwareData = nullptr;
    copy.decals = nullptr;
    copy.clientEntity = nullptr;
    copy.colorMeshes = nullptr;
    return std::string(reinterpret_cast<const char*>(&copy), sizeof copy);
}

// Writer plus the set of model headers already written in full.
class Recorder {
public:
    explicit Recorder(conform::Writer* writer) : writer_(writer) {}
    conform::Writer& writer() { return *writer_; }

    // True the first time a header is mentioned: the caller writes the model's bytes then, and a null field afterwards.
    bool firstSight(const void* object) {
        std::lock_guard<std::mutex> lock(mutex_);
        return seen_.insert(object).second;
    }

private:
    conform::Writer* writer_;
    std::mutex mutex_;
    std::unordered_set<const void*> seen_;
};

}   // namespace sr
