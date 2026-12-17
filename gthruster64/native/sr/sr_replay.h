// Replay engine for studiorender traces: runs a recorded trace against any VStudioRender025 object (the stock DLL, our
// DLL, a fake) and compares every result and out-parameter with what was recorded.
//
//   sr::Replayer replayer(trace);
//   candidate->Connect(...)   // with a factory that answers VStudioDataCache005 with replayer.dataCache()
//   sr::ReplayResult result = replayer.run(candidate);
//
// The trace carries each model's bytes the first time a header appears (LoadModel) and its vertex file when the stock DLL
// asked the data cache for it, so a replay needs no game files. Host objects in a trace (materials, meshes, decal lists) are
// handles of the recording run: an argument handle is mapped to a dummy object of the replay, an output handle is bound
// to the object the candidate returned, and later uses translate. Handle values are never compared, only null against non-null.
//
// Not replayed: the IAppSystem lifecycle (the harness drives it), GetTriangles (its output holds utility vectors) and the
// destructor. They are counted as skipped.
#pragma once
#include "sr_proxy.h"

#include <array>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>

namespace sr {

struct ReplayOptions {
    size_t maxDiffs = 20;      // lines kept in ReplayResult::lines; every difference is counted
};

struct ReplayResult {
    size_t records = 0;
    size_t replayed = 0;
    size_t skippedLifecycle = 0;      // slots the harness drives itself, GetTriangles, the destructor
    size_t skippedOther = 0;          // a model the trace never defined, a handle never seen
    size_t diffs = 0;
    std::array<size_t, kStudioRenderSlotCount> slotRecords{};     // the slot coverage matrix: recorded
    std::array<size_t, kStudioRenderSlotCount> slotReplayed{};    // ... and replayed
    std::array<size_t, kStudioRenderSlotCount> slotDiffs{};
    std::vector<std::string> lines;
};

namespace replay_detail {

// The VStudioDataCache005 object a candidate is connected to: serves the vertex file recorded for a header.
class ReplayDataCache {
public:
    ReplayDataCache() : object_{vtable().slots, this} {}
    ReplayDataCache(const ReplayDataCache&) = delete;
    ReplayDataCache& operator=(const ReplayDataCache&) = delete;

    void* object() { return &object_; }
    void add(const void* liveHdr, const ModelFiles* files) { byHeader_[liveHdr] = files; }
    const void* vertexFile(const void* liveHdr) const {
        const auto found = byHeader_.find(liveHdr);
        return found != byHeader_.end() && !found->second->vvd.empty() ? found->second->vvd.data() : nullptr;
    }

private:
    struct Object {
        void** vptr;               // COM-style: what a caller sees is a pointer to a vptr
        ReplayDataCache* owner;
    } object_;
    std::unordered_map<const void*, const ModelFiles*> byHeader_;

    struct Table {
        void* slots[kDataCacheSlotCount];
        Table() {
            slots[0] = (void*)&lifecycleTrue;  slots[1] = (void*)&lifecycleVoid;  slots[2] = (void*)&queryNone;
            slots[3] = (void*)&lifecycleInt;   slots[4] = (void*)&lifecycleVoid;
            slots[kDataCacheVerifyHeaders] = (void*)&verify;
            slots[kDataCacheCacheVertexData] = (void*)&cache;
        }
    };
    static Table& vtable() { static Table table; return table; }
    static ReplayDataCache* from(void* object) { return static_cast<Object*>(object)->owner; }
    static bool lifecycleTrue(void*, CreateInterfaceFn) { return true; }
    static void lifecycleVoid(void*) {}
    static int lifecycleInt(void*) { return 0; }
    static void* queryNone(void*, const char*) { return nullptr; }
    static bool verify(void*, void*) { return true; }
    static void* cache(void* self, void* hdr) { return const_cast<void*>(from(self)->vertexFile(hdr)); }
};

}   // namespace replay_detail

class Replayer {
public:
    explicit Replayer(const conform::Trace& trace, const ReplayOptions& options = {}) : trace_(trace), options_(options) { prescan(); }

    // The object to answer VStudioDataCache005 with when connecting the candidate.
    void* dataCache() { return cache_.object(); }

    ReplayResult run(IStudioRenderGMod* candidate) {
        candidate_ = candidate;
        result_ = ReplayResult();
        result_.records = trace_.recs.size();
        for (const conform::Rec& call : trace_.recs) replayOne(call);
        return std::move(result_);
    }

private:
    using Files = ModelFiles;
    using Reader = conform::RecReader;

    const conform::Trace& trace_;
    ReplayOptions options_;
    IStudioRenderGMod* candidate_ = nullptr;
    ReplayResult result_;
    const conform::Rec* current_ = nullptr;
    int currentSlot_ = -1;

    replay_detail::ReplayDataCache cache_;
    std::unordered_map<int64_t, std::unique_ptr<Files>> models_;             // recorded header -> files
    std::unordered_map<int64_t, int64_t> liveHandles_;                       // recorded handle -> live handle
    std::deque<std::array<uint64_t, 16>> dummies_;                           // stand-ins for host objects
    std::deque<StudioHardwareData> hardwareData_;
    std::unordered_map<int64_t, StudioHardwareData*> hardwareByHandle_;
    std::deque<std::vector<StudioLodData>> lodStorage_;

    // --- trace pre-scan: models and vertex files must exist before the call that needs them

    void prescan() {
        for (const conform::Rec& call : trace_.recs) {
            Reader in(call);
            if (call.iface() == kIfaceStudioRender && call.slot() == S_LoadModel) {
                const int64_t hdr = in.nextInt();
                bool noMdl = false, noVtx = false;
                const std::string mdl = in.nextBytes(&noMdl);
                const std::string vtx = in.nextBytes(&noVtx);
                if (in.malformed() || noMdl) continue;
                std::unique_ptr<Files>& files = models_[hdr];
                if (!files) files = std::make_unique<Files>();
                files->mdl.assign(mdl.begin(), mdl.end());
                if (!noVtx) files->vtx.assign(vtx.begin(), vtx.end());
            }
        }
        for (const conform::Rec& call : trace_.recs) {
            if (call.iface() != kIfaceDataCache || call.slot() != kDataCacheCacheVertexData) continue;
            Reader in(call);
            const int64_t hdr = in.nextInt();
            in.nextInt();
            bool noBytes = false;
            const std::string vvd = in.nextBytes(&noBytes);
            const auto found = models_.find(hdr);
            if (in.malformed() || noBytes || found == models_.end()) continue;
            found->second->vvd.assign(vvd.begin(), vvd.end());
        }
        for (auto& [hdr, files] : models_) cache_.add(files->mdl.data(), files.get());
    }

    // --- diff reporting

    void addDiff(const char* field, const std::string& recorded, const std::string& actual) {
        ++result_.diffs;
        if (currentSlot_ >= 0) ++result_.slotDiffs[currentSlot_];
        if (result_.lines.size() >= options_.maxDiffs) return;
        char prefix[96];
        snprintf(prefix, sizeof prefix, "#%llu %s: ", static_cast<unsigned long long>(current_->seq), traceCodeName(current_->code));
        result_.lines.push_back(std::string(prefix) + field + ": recorded " + recorded + ", got " + actual);
    }
    void expectInt(const char* field, int64_t recorded, int64_t actual) {
        if (recorded != actual) addDiff(field, std::to_string(recorded), std::to_string(actual));
    }
    void expectBits(const char* field, uint64_t recorded, float actual) {
        if (static_cast<uint32_t>(recorded) != floatBits(actual)) addDiff(field, std::to_string(bitsToFloat(recorded)), std::to_string(actual));
    }
    // Compares bytes [from, to) of a recorded block with what the candidate produced.
    void expectBytes(const char* field, bool recordedNull, const std::string& recorded, const void* actual, size_t actualLength,
                     size_t from = 0, size_t to = SIZE_MAX) {
        if (recordedNull) {
            if (actual && actualLength) addDiff(field, "NULL", std::to_string(actualLength) + " bytes");
            return;
        }
        if (recorded.size() != actualLength) {
            addDiff(field, std::to_string(recorded.size()) + " bytes", std::to_string(actualLength) + " bytes");
            return;
        }
        to = std::min(to, actualLength);
        for (size_t k = from; k < to; ++k) {
            if (recorded[k] != static_cast<const char*>(actual)[k]) {
                addDiff(field, std::to_string(recorded.size()) + " bytes", "first difference at offset " + std::to_string(k));
                return;
            }
        }
    }

    // --- handles

    void* dummyFor(int64_t recorded) {
        if (recorded == 0) return nullptr;
        const auto found = liveHandles_.find(recorded);
        if (found != liveHandles_.end()) return reinterpret_cast<void*>(found->second);
        dummies_.emplace_back();
        void* live = dummies_.back().data();
        liveHandles_[recorded] = reinterpret_cast<int64_t>(live);
        return live;
    }
    // An output handle: bind it to what the candidate returned, and complain when only one side has an object.
    void bindOutput(const char* field, int64_t recorded, const void* live) {
        if ((recorded != 0) != (live != nullptr)) {
            addDiff(field, recorded ? "non-null" : "null", live ? "non-null" : "null");
            return;
        }
        if (recorded) liveHandles_[recorded] = reinterpret_cast<int64_t>(live);
    }
    StudioHardwareData* hardwareFor(int64_t recorded) {
        if (recorded == 0) return nullptr;
        StudioHardwareData*& slot = hardwareByHandle_[recorded];
        if (!slot) {
            hardwareData_.emplace_back();
            slot = &hardwareData_.back();
        }
        return slot;
    }
    const uint8_t* headerFor(int64_t recorded) {
        const auto found = models_.find(recorded);
        return found == models_.end() ? nullptr : found->second->mdl.data();
    }

    // --- the info block shared by the draw slots

    struct InfoBlock {
        DrawModelInfo info;
        bool usable = true;
        std::array<ColorMeshInfo, 1> colorMeshes{};
    };
    bool readInfo(Reader& in, InfoBlock* out) {
        const int64_t hdr = in.nextInt(), hw = in.nextInt(), decals = in.nextInt();
        const bool hasEntity = in.nextInt() != 0, hasColorMeshes = in.nextInt() != 0;
        bool isNull = false;
        const std::string bytes = in.nextBytes(&isNull);
        if (in.malformed() || isNull || bytes.size() != sizeof(DrawModelInfo)) return false;
        memcpy(&out->info, bytes.data(), sizeof out->info);
        if (hdr && !headerFor(hdr)) return false;
        out->info.studioHdr = hdr ? const_cast<uint8_t*>(headerFor(hdr)) : nullptr;
        out->info.hardwareData = hardwareFor(hw);
        out->info.decals = dummyFor(decals);
        out->info.clientEntity = hasEntity ? dummyFor(-1) : nullptr;
        out->info.colorMeshes = hasColorMeshes ? out->colorMeshes.data() : nullptr;
        return true;
    }

    // --- dispatch

    void replayOne(const conform::Rec& call) {
        current_ = &call;
        currentSlot_ = -1;
        if (call.iface() != kIfaceStudioRender) return;     // data cache records feed the pre-scan
        const int slot = call.slot();
        if (slot >= kStudioRenderSlotCount) return;
        ++result_.slotRecords[slot];
        currentSlot_ = slot;
        Reader in(call);
        const size_t diffsBefore = result_.diffs;
        (void)diffsBefore;
        const bool replayed = dispatch(slot, in);
        if (in.malformed()) addDiff("record", "fields of the slot", "malformed record");
        if (replayed) {
            ++result_.replayed;
            ++result_.slotReplayed[slot];
        }
    }

    // Returns false when the call was skipped.
    bool dispatch(int slot, Reader& in);
    bool replayLoadModel(Reader& in);
    bool replayDraw(int slot, Reader& in);
    bool replayLighting(int slot, Reader& in);
    bool skipped(bool lifecycle) {
        ++(lifecycle ? result_.skippedLifecycle : result_.skippedOther);
        return false;
    }
};

inline bool Replayer::dispatch(int slot, Reader& in) {
    IStudioRenderGMod& c = *candidate_;
    switch (slot) {
    case S_Connect: case S_Disconnect: case S_QueryInterface: case S_Init: case S_Shutdown:
    case S_GetTriangles: case S_Destructor:
        return skipped(true);
    case S_BeginFrame: c.BeginFrame(); return true;
    case S_EndFrame: c.EndFrame(); return true;
    case S_MatStub: c.MatStub(static_cast<MaterialSystem*>(dummyFor(in.nextInt()))); return true;
    case S_UpdateConfig: {
        bool isNull = false;
        const std::string bytes = in.nextBytes(&isNull);
        if (isNull || bytes.size() != sizeof(StudioRenderConfig)) return skipped(false);
        StudioRenderConfig config;
        memcpy(&config, bytes.data(), sizeof config);
        c.UpdateConfig(config);
        return true;
    }
    case S_GetCurrentConfig: {
        bool isNull = false;
        const std::string recorded = in.nextBytes(&isNull);
        StudioRenderConfig config{};
        c.GetCurrentConfig(config);
        expectBytes("config", isNull, recorded, &config, sizeof config);
        return true;
    }
    case S_LoadModel: return replayLoadModel(in);
    case S_UnloadModel: {
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        if (!hw) return skipped(false);
        c.UnloadModel(hw);
        return true;
    }
    case S_RefreshStudioHdr: {
        const int64_t hdr = in.nextInt();
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        if (hdr && !headerFor(hdr)) return skipped(false);
        c.RefreshStudioHdr(const_cast<uint8_t*>(headerFor(hdr)), hw);
        return true;
    }
    case S_SetEyeViewTarget: {
        const int64_t hdr = in.nextInt();
        const int body = static_cast<int>(in.nextInt());
        bool isNull = false;
        const std::string target = in.nextBytes(&isNull);
        if ((hdr && !headerFor(hdr)) || isNull || target.size() != sizeof(Vec3)) return skipped(false);
        Vec3 position;
        memcpy(&position, target.data(), sizeof position);
        c.SetEyeViewTarget(headerFor(hdr), body, position);
        return true;
    }
    case S_GetNumAmbientLightSamples: expectInt("ret", in.nextInt(), c.GetNumAmbientLightSamples()); return true;
    case S_GetAmbientLightDirections: {
        bool isNull = false;
        const std::string recorded = in.nextBytes(&isNull);
        const Vec3* ret = c.GetAmbientLightDirections();
        expectBytes("directions", isNull, recorded, ret, ret ? kAmbientCubeVec3Bytes : 0);
        return true;
    }
    case S_SetAmbientLightColorsVec3: case S_SetAmbientLightColorsVec4: {
        bool isNull = false;
        const std::string colors = in.nextBytes(&isNull);
        const bool wide = slot == S_SetAmbientLightColorsVec4;
        if (isNull || colors.size() != (wide ? kAmbientCubeVec4Bytes : kAmbientCubeVec3Bytes)) return skipped(false);
        Vec4 cube[kAmbientCubeSides];
        memcpy(cube, colors.data(), colors.size());
        if (wide) c.SetAmbientLightColorsVec4(cube);
        else c.SetAmbientLightColorsVec3(reinterpret_cast<const Vec3*>(cube));
        return true;
    }
    case S_SetLocalLights: {
        const int count = static_cast<int>(in.nextInt());
        bool isNull = false;
        const std::string lights = in.nextBytes(&isNull);
        std::vector<LightDesc> copy(lights.size() / sizeof(LightDesc));
        if (!copy.empty()) memcpy(copy.data(), lights.data(), copy.size() * sizeof(LightDesc));
        c.SetLocalLights(count, isNull ? nullptr : copy.data());
        return true;
    }
    case S_SetViewState: {
        bool isNull = false;
        const std::string bytes = in.nextBytes(&isNull);
        if (isNull || bytes.size() != 4 * sizeof(Vec3)) return skipped(false);
        Vec3 state[4];
        memcpy(state, bytes.data(), sizeof state);
        c.SetViewState(state[0], state[1], state[2], state[3]);
        return true;
    }
    case S_LockFlexWeights: {
        const int count = static_cast<int>(in.nextInt());
        const bool wantWeights = in.nextInt() != 0, wantDelayed = in.nextInt() != 0;
        const bool gotWeights = in.nextInt() != 0, gotDelayed = in.nextInt() != 0;
        float* weights = nullptr;
        float* delayed = nullptr;
        c.LockFlexWeights(count, wantWeights ? &weights : nullptr, wantDelayed ? &delayed : nullptr);
        expectInt("weights", gotWeights, weights != nullptr);
        expectInt("delayedWeights", gotDelayed, delayed != nullptr);
        return true;
    }
    case S_UnlockFlexWeights: c.UnlockFlexWeights(); return true;
    case S_LockBoneMatrices: {
        const int count = static_cast<int>(in.nextInt());
        const bool recorded = in.nextInt() != 0;
        expectInt("matrices", recorded, c.LockBoneMatrices(count) != nullptr);
        return true;
    }
    case S_UnlockBoneMatrices: c.UnlockBoneMatrices(); return true;
    case S_GetNumLods: {
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        const int64_t recorded = in.nextInt();
        if (!hw) return skipped(false);
        expectInt("ret", recorded, c.GetNumLods(*hw));
        return true;
    }
    case S_GetLodSwitchValue: {
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        const int lod = static_cast<int>(in.nextInt());
        const uint64_t recorded = static_cast<uint64_t>(in.nextInt());
        if (!hw) return skipped(false);
        expectBits("ret", recorded, c.GetLodSwitchValue(*hw, lod));
        return true;
    }
    case S_SetLodSwitchValue: {
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        const int lod = static_cast<int>(in.nextInt());
        const float value = bitsToFloat(static_cast<uint64_t>(in.nextInt()));
        if (!hw) return skipped(false);
        c.SetLodSwitchValue(*hw, lod, value);
        return true;
    }
    case S_SetColorModulation: {
        bool isNull = false;
        const std::string bytes = in.nextBytes(&isNull);
        float color[3] = {};
        if (!isNull && bytes.size() == sizeof color) memcpy(color, bytes.data(), sizeof color);
        c.SetColorModulation(isNull ? nullptr : color);
        return true;
    }
    case S_SetAlphaModulation: c.SetAlphaModulation(bitsToFloat(static_cast<uint64_t>(in.nextInt()))); return true;
    case S_DrawModel: case S_DrawModelStaticProp: case S_DrawStaticPropDecals: case S_DrawStaticPropShadows:
    case S_GetPerfStats: case S_DrawModelArray:
        return replayDraw(slot, in);
    case S_ForcedMaterialOverride: {
        Material* material = static_cast<Material*>(dummyFor(in.nextInt()));
        c.ForcedMaterialOverride(material, static_cast<OverrideType>(in.nextInt()));
        return true;
    }
    case S_CreateDecalList: {
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        const int64_t recorded = in.nextInt();
        if (!hw) return skipped(false);
        bindOutput("decal list", recorded, c.CreateDecalList(hw));
        return true;
    }
    case S_DestroyDecalList: c.DestroyDecalList(dummyFor(in.nextInt())); return true;
    case S_AddDecal: {
        DecalHandle list = dummyFor(in.nextInt());
        const int64_t hdr = in.nextInt();
        in.nextInt();
        bool noBones = false, noRay = false, noUp = false;
        const std::string bones = in.nextBytes(&noBones);
        const std::string ray = in.nextBytes(&noRay);
        const std::string up = in.nextBytes(&noUp);
        Material* material = static_cast<Material*>(dummyFor(in.nextInt()));
        const float radius = bitsToFloat(static_cast<uint64_t>(in.nextInt()));
        const int body = static_cast<int>(in.nextInt());
        const bool noPokethru = in.nextInt() != 0;
        const int maxLod = static_cast<int>(in.nextInt());
        if ((hdr && !headerFor(hdr)) || noRay || noUp || ray.size() != kRayBytes || up.size() != sizeof(Vec3)) return skipped(false);
        std::vector<uint8_t> boneCopy(bones.begin(), bones.end());
        Vec3 direction;
        memcpy(&direction, up.data(), sizeof direction);
        c.AddDecal(list, const_cast<uint8_t*>(headerFor(hdr)), noBones ? nullptr : reinterpret_cast<Matrix3x4*>(boneCopy.data()), ray.data(),
                   direction, material, radius, body, noPokethru, maxLod);
        return true;
    }
    case S_ComputeLighting: case S_ComputeLightingConstDirectional: return replayLighting(slot, in);
    case S_AddShadow: {
        Material* material = static_cast<Material*>(dummyFor(in.nextInt()));
        ProxyData proxyData = dummyFor(in.nextInt());
        bool noFlash = false, noMatrix = false;
        std::string flash = in.nextBytes(&noFlash);
        std::string matrix = in.nextBytes(&noMatrix);
        Texture* depth = static_cast<Texture*>(dummyFor(in.nextInt()));
        Matrix4x4 worldToTexture{};
        if (!noMatrix && matrix.size() == sizeof worldToTexture) memcpy(&worldToTexture, matrix.data(), sizeof worldToTexture);
        c.AddShadow(material, proxyData, noFlash ? nullptr : reinterpret_cast<FlashlightState*>(flash.data()), noMatrix ? nullptr : &worldToTexture, depth);
        return true;
    }
    case S_ClearAllShadows: c.ClearAllShadows(); return true;
    case S_ComputeModelLod: {
        StudioHardwareData* hw = hardwareFor(in.nextInt());
        const float size = bitsToFloat(static_cast<uint64_t>(in.nextInt()));
        const bool wantMetric = in.nextInt() != 0;
        const int64_t recordedLod = in.nextInt();
        const uint64_t recordedMetric = static_cast<uint64_t>(in.nextInt());
        if (!hw) return skipped(false);
        float metric = 0;
        expectInt("ret", recordedLod, c.ComputeModelLod(hw, size, wantMetric ? &metric : nullptr));
        if (wantMetric) expectBits("metric", recordedMetric, metric);
        return true;
    }
    case S_GetMaterialList: {
        const int64_t hdr = in.nextInt();
        const int count = static_cast<int>(in.nextInt());
        const bool wantList = in.nextInt() != 0;
        const int64_t recordedRet = in.nextInt();
        if (hdr && !headerFor(hdr)) return skipped(false);
        std::vector<Material*> list(static_cast<size_t>(std::clamp(count, 0, kMaxTracedMaterials)));
        const int ret = c.GetMaterialList(const_cast<uint8_t*>(headerFor(hdr)), count, wantList ? list.data() : nullptr);
        expectInt("ret", recordedRet, ret);
        for (int k = 0; k < std::clamp<int>(static_cast<int>(recordedRet), 0, std::min(count, kMaxTracedMaterials)) && wantList; ++k)
            bindOutput("material", in.nextInt(), k < ret ? list[k] : nullptr);
        return true;
    }
    case S_GetMaterialListFromBodyAndSkin: {
        const MdlHandle handle = static_cast<MdlHandle>(in.nextInt());
        const int skin = static_cast<int>(in.nextInt()), body = static_cast<int>(in.nextInt()), count = static_cast<int>(in.nextInt());
        const bool wantList = in.nextInt() != 0;
        const int64_t recordedRet = in.nextInt();
        std::vector<Material*> list(static_cast<size_t>(std::clamp(count, 0, kMaxTracedMaterials)));
        const int ret = c.GetMaterialListFromBodyAndSkin(handle, skin, body, count, wantList ? list.data() : nullptr);
        expectInt("ret", recordedRet, ret);
        for (int k = 0; k < std::clamp<int>(static_cast<int>(recordedRet), 0, std::min(count, kMaxTracedMaterials)) && wantList; ++k)
            bindOutput("material", in.nextInt(), k < ret ? list[k] : nullptr);
        return true;
    }
    case S_SetModelMaterialOverride: c.SetModelMaterialOverride(static_cast<Material*>(dummyFor(in.nextInt()))); return true;
    case S_ForcedMaterialOverrideByIndex: {
        const int index = static_cast<int>(in.nextInt());
        Material* material = static_cast<Material*>(dummyFor(in.nextInt()));
        c.ForcedMaterialOverrideByIndex(index, material, in.nextInt() != 0);
        return true;
    }
    case S_ResetMaterialOverridesByIndex: c.ResetMaterialOverridesByIndex(); return true;
    case S_SetRenderMeshCount: c.SetRenderMeshCount(static_cast<int>(in.nextInt())); return true;
    case S_SetRenderMesh: {
        const int index = static_cast<int>(in.nextInt());
        Mesh* mesh = static_cast<Mesh*>(dummyFor(in.nextInt()));
        Material* material = static_cast<Material*>(dummyFor(in.nextInt()));
        bool isNull = false;
        const std::string bytes = in.nextBytes(&isNull);
        Matrix4x4 matrix{};
        if (!isNull && bytes.size() == sizeof matrix) memcpy(&matrix, bytes.data(), sizeof matrix);
        c.SetRenderMesh(index, mesh, material, matrix);
        return true;
    }
    default:
        return skipped(true);
    }
}

inline bool Replayer::replayLoadModel(Reader& in) {
    const int64_t hdr = in.nextInt();
    bool noMdl = false, noVtx = false;
    in.nextBytes(&noMdl);
    in.nextBytes(&noVtx);
    StudioHardwareData* hw = hardwareFor(in.nextInt());
    const int rootLodIn = static_cast<int>(in.nextInt());
    const bool recordedRet = in.nextInt() != 0;
    const int recordedRootLod = static_cast<int>(in.nextInt());
    const int recordedLods = static_cast<int>(in.nextInt());
    const int recordedMeshes = static_cast<int>(in.nextInt());
    const auto found = models_.find(hdr);
    if (!hw || found == models_.end() || found->second->vtx.empty()) return skipped(false);

    *hw = StudioHardwareData{};
    hw->rootLod = rootLodIn;
    const bool ret = candidate_->LoadModel(found->second->mdl.data(), found->second->vtx.data(), hw);
    expectInt("ret", recordedRet, ret);
    expectInt("rootLod", recordedRootLod, hw->rootLod);
    expectInt("numLods", recordedLods, hw->numLods);
    expectInt("numStudioMeshes", recordedMeshes, hw->numStudioMeshes);
    const int lods = std::clamp(recordedLods, 0, kMaxTracedLods);
    for (int l = 0; l < lods; ++l) {
        const float recordedSwitch = bitsToFloat(static_cast<uint64_t>(in.nextInt()));
        const int recordedMaterials = static_cast<int>(in.nextInt());
        const int recordedDecalBones = static_cast<int>(in.nextInt());
        const bool have = hw->lods && l < hw->numLods;
        if (have) {
            expectBits("switchPoint", floatBits(recordedSwitch), hw->lods[l].switchPoint);
            expectInt("numMaterials", recordedMaterials, hw->lods[l].numMaterials);
            expectInt("decalBoneCount", recordedDecalBones, hw->lods[l].decalBoneCount);
        }
        for (int m = 0; m < std::clamp(recordedMaterials, 0, kMaxTracedMaterials); ++m)
            bindOutput("material", in.nextInt(), have && m < hw->lods[l].numMaterials && hw->lods[l].materials ? hw->lods[l].materials[m] : nullptr);
    }
    return true;
}

inline bool Replayer::replayDraw(int slot, Reader& in) {
    IStudioRenderGMod& c = *candidate_;
    InfoBlock block;
    DrawModelResults results{};
    bool wantResults = false;
    if (slot == S_GetPerfStats) wantResults = in.nextInt() != 0;
    if (slot == S_DrawModel) wantResults = in.nextInt() != 0;
    if (!readInfo(in, &block)) return skipped(false);
    DrawModelInfo& info = block.info;

    if (slot == S_GetPerfStats) {
        const bool wantSpew = in.nextInt() != 0;
        bool isNull = false;
        const std::string recorded = in.nextBytes(&isNull);
        const int64_t recordedCount = in.nextInt();
        (void)wantSpew;
        c.GetPerfStats(wantResults ? &results : nullptr, info, nullptr);
        if (wantResults) {
            expectBytes("results", isNull, recorded, &results, kResultsPrefixBytes, 0, kResultsPrefixBytes);
            expectInt("materialCount", recordedCount, results.materialCount);
        }
        return true;
    }

    if (slot == S_DrawModel) {
        const int boneCount = static_cast<int>(in.nextInt());
        bool noBones = false, noFlex = false, noDelayed = false, noOrigin = false;
        const std::string bones = in.nextBytes(&noBones);
        in.nextInt();
        const std::string flex = in.nextBytes(&noFlex);
        const std::string delayed = in.nextBytes(&noDelayed);
        const std::string originBytes = in.nextBytes(&noOrigin);
        const int flags = static_cast<int>(in.nextInt());
        const int recordedLod = static_cast<int>(in.nextInt());
        bool noPrefix = false;
        const std::string prefix = in.nextBytes(&noPrefix);
        in.nextInt();
        if (noOrigin || originBytes.size() != sizeof(Vec3) || bones.size() != (noBones ? 0 : static_cast<size_t>(boneCount) * kMatrix3x4Bytes)) return skipped(false);
        std::vector<uint8_t> boneCopy(bones.begin(), bones.end());
        std::vector<float> flexCopy(flex.size() / sizeof(float)), delayedCopy(delayed.size() / sizeof(float));
        if (!flexCopy.empty()) memcpy(flexCopy.data(), flex.data(), flex.size());
        if (!delayedCopy.empty()) memcpy(delayedCopy.data(), delayed.data(), delayed.size());
        Vec3 origin;
        memcpy(&origin, originBytes.data(), sizeof origin);
        c.DrawModel(wantResults ? &results : nullptr, info, noBones ? nullptr : reinterpret_cast<Matrix3x4*>(boneCopy.data()),
                    noFlex ? nullptr : flexCopy.data(), noDelayed ? nullptr : delayedCopy.data(), origin, flags);
        expectInt("lod", recordedLod, info.lod);
        // A queued stock draw writes only the LOD fields of the results (docs/gmod-studiorender.md 4.1).
        if (wantResults) expectBytes("results.lod", noPrefix, prefix, &results, kResultsPrefixBytes, offsetof(DrawModelResults, lodUsed), offsetof(DrawModelResults, padding0));
        return true;
    }

    if (slot == S_DrawModelArray) {
        const int arrayCount = static_cast<int>(in.nextInt());
        const int stride = static_cast<int>(in.nextInt());
        bool noInstances = false;
        const std::string instances = in.nextBytes(&noInstances);
        const int flags = static_cast<int>(in.nextInt());
        const int recordedLod = static_cast<int>(in.nextInt());
        std::vector<uint8_t> copy(instances.begin(), instances.end());
        c.DrawModelArray(info, arrayCount, noInstances ? nullptr : reinterpret_cast<ModelArrayInstance*>(copy.data()), stride, flags);
        expectInt("lod", recordedLod, info.lod);
        return true;
    }

    // static prop family: matrix, [flags]
    bool noMatrix = false;
    const std::string matrixBytes = in.nextBytes(&noMatrix);
    Matrix3x4 matrix;
    if (noMatrix || matrixBytes.size() != sizeof matrix) return skipped(false);
    memcpy(matrix, matrixBytes.data(), sizeof matrix);
    const int flags = slot == S_DrawStaticPropDecals ? 0 : static_cast<int>(in.nextInt());
    const int recordedLod = static_cast<int>(in.nextInt());
    if (slot == S_DrawModelStaticProp) c.DrawModelStaticProp(info, matrix, flags);
    else if (slot == S_DrawStaticPropDecals) c.DrawStaticPropDecals(info, matrix);
    else c.DrawStaticPropShadows(info, matrix, flags);
    expectInt("lod", recordedLod, info.lod);
    return true;
}

inline bool Replayer::replayLighting(int slot, Reader& in) {
    const bool hasAmbient = in.nextInt() != 0;
    bool noAmbient = false, noLights = false, noPoint = false, noNormal = false, noOut = false;
    const std::string ambient = in.nextBytes(&noAmbient);
    const int lightCount = static_cast<int>(in.nextInt());
    const std::string lights = in.nextBytes(&noLights);
    const std::string pointBytes = in.nextBytes(&noPoint);
    const std::string normalBytes = in.nextBytes(&noNormal);
    const float directional = slot == S_ComputeLightingConstDirectional ? bitsToFloat(static_cast<uint64_t>(in.nextInt())) : 0.0f;
    const std::string recorded = in.nextBytes(&noOut);
    if (noPoint || noNormal || pointBytes.size() != sizeof(Vec3) || normalBytes.size() != sizeof(Vec3)) return skipped(false);

    Vec3 cube[kAmbientCubeSides] = {};
    if (hasAmbient && ambient.size() == sizeof cube) memcpy(cube, ambient.data(), sizeof cube);
    std::vector<LightDesc> lightCopy(lights.size() / sizeof(LightDesc));
    if (!lightCopy.empty()) memcpy(lightCopy.data(), lights.data(), lightCopy.size() * sizeof(LightDesc));
    Vec3 point, normal, lighting{};
    memcpy(&point, pointBytes.data(), sizeof point);
    memcpy(&normal, normalBytes.data(), sizeof normal);
    if (slot == S_ComputeLighting)
        candidate_->ComputeLighting(hasAmbient ? cube : nullptr, lightCount, noLights ? nullptr : lightCopy.data(), point, normal, lighting);
    else
        candidate_->ComputeLightingConstDirectional(hasAmbient ? cube : nullptr, lightCount, noLights ? nullptr : lightCopy.data(), point, normal, lighting, directional);
    expectBytes("lighting", noOut, recorded, &lighting, sizeof lighting);
    return true;
}

}   // namespace sr
