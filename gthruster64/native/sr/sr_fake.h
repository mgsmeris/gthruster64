// Test doubles for the studiorender harness: a deterministic fake VStudioRender025 (derived from the 53-slot interface of
// the header, so its vtable is the header's), the host's data cache, and a scripted scene that drives every covered slot.
//
// The fake stands in for the stock DLL. It builds real hardware data from real model files (LOD count and switch points
// from the .vtx, one material per texture of the .mdl), and every other method is a deterministic function of its
// arguments and of the state the setters stored, so a trace recorded from one fake replays against a fresh one with no
// differences, and against a fake with one deliberate mutation with differences at exactly the mutated slot.
#pragma once
#include "gmod/istudiorender_gmod.h"
#include "mdl_view.h"
#include "sr_proxy.h"

#include <array>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>

namespace sr::fake {

// One deliberate difference per value; the self test replays against each and expects it on its own slot.
enum Mutation : uint64_t {
    kMutGetNumLods = 1ull << 0,
    kMutGetLodSwitchValue = 1ull << 1,
    kMutComputeModelLod = 1ull << 2,
    kMutComputeLighting = 1ull << 3,
    kMutComputeLightingConst = 1ull << 4,
    kMutDrawModelLod = 1ull << 5,
    kMutStaticPropLod = 1ull << 6,
    kMutGetMaterialList = 1ull << 7,
    kMutGetMaterialListFromBody = 1ull << 8,
    kMutGetNumAmbientSamples = 1ull << 9,
    kMutAmbientDirections = 1ull << 10,
    kMutGetCurrentConfig = 1ull << 11,
    kMutLoadModelLods = 1ull << 12,
    kMutCreateDecalListNull = 1ull << 13,
    kMutLockBoneMatricesNull = 1ull << 14,
    kMutLockFlexWeightsNull = 1ull << 15,
    kMutPerfStats = 1ull << 16,
    kMutDrawModelArrayLod = 1ull << 17,
    kMutDecalsLod = 1ull << 18,
    kMutShadowsLod = 1ull << 19,
    kMutDrawModelResultsLod = 1ull << 20,
    kMutLoadModelSwitchPoint = 1ull << 21,
};

struct HostMaterialPool {
    Material* find(const std::string& name) {
        std::unique_ptr<std::array<uint64_t, 2>>& slot = objects_[name];
        if (!slot) slot = std::make_unique<std::array<uint64_t, 2>>();
        return reinterpret_cast<Material*>(slot.get());
    }
private:
    std::map<std::string, std::unique_ptr<std::array<uint64_t, 2>>> objects_;
};

// The engine's data cache as the stock DLL sees it: serves the vertex file of a model by header pointer.
class HostDataCache {
public:
    HostDataCache() : object_{vtable().slots, this} {}
    HostDataCache(const HostDataCache&) = delete;
    HostDataCache& operator=(const HostDataCache&) = delete;

    void* object() { return &object_; }
    void add(const void* hdr, const std::vector<uint8_t>* vvd) { files_[hdr] = vvd; }
    // A factory that answers only "VStudioDataCache005", with `answer` (this object or a proxy of it).
    static CreateInterfaceFn factoryFor(void* answer) {
        static void* current;
        current = answer;
        return [](const char* name, int* code) -> void* {
            const bool match = strcmp(name, "VStudioDataCache005") == 0;
            if (code) *code = match ? 0 : 1;
            return match ? current : nullptr;
        };
    }

private:
    struct Object { void** vptr; HostDataCache* owner; } object_;
    std::unordered_map<const void*, const std::vector<uint8_t>*> files_;

    struct Table {
        void* slots[kDataCacheSlotCount];
        Table() {
            slots[0] = (void*)&connect; slots[1] = (void*)&noop; slots[2] = (void*)&query; slots[3] = (void*)&init; slots[4] = (void*)&noop;
            slots[kDataCacheVerifyHeaders] = (void*)&verify;
            slots[kDataCacheCacheVertexData] = (void*)&cache;
        }
    };
    static Table& vtable() { static Table table; return table; }
    static bool connect(void*, CreateInterfaceFn) { return true; }
    static void noop(void*) {}
    static void* query(void*, const char*) { return nullptr; }
    static int init(void*) { return 0; }
    static bool verify(void*, void*) { return true; }
    static void* cache(void* self, void* hdr) {
        auto& files = static_cast<Object*>(self)->owner->files_;
        const auto found = files.find(hdr);
        return found == files.end() ? nullptr : const_cast<uint8_t*>(found->second->data());
    }
};

class FakeStudioRender final : public IStudioRenderGMod {
public:
    explicit FakeStudioRender(HostMaterialPool* materials, uint64_t mutations = 0) : materials_(materials), mutations_(mutations) {}

    int lastSlot() const { return lastSlot_; }
    static inline int destroyed = 0;     // destructor calls, for the slot 52 test

    // IAppSystem
    bool Connect(CreateInterfaceFn factory) override {
        mark(S_Connect);
        dataCache_ = factory ? factory("VStudioDataCache005", nullptr) : nullptr;
        return dataCache_ != nullptr;
    }
    void Disconnect() override { mark(S_Disconnect); dataCache_ = nullptr; }
    void* QueryInterface(const char* name) override { mark(S_QueryInterface); return strcmp(name, "VStudioRender025") == 0 ? this : nullptr; }
    int Init() override { mark(S_Init); return 0; }
    void Shutdown() override { mark(S_Shutdown); }

    void BeginFrame() override { mark(S_BeginFrame); ++frames_; }
    void EndFrame() override { mark(S_EndFrame); }
    void MatStub(MaterialSystem*) override { mark(S_MatStub); }
    void UpdateConfig(const StudioRenderConfig& config) override { mark(S_UpdateConfig); config_ = config; }
    void GetCurrentConfig(StudioRenderConfig& config) override {
        mark(S_GetCurrentConfig);
        config = config_;
        if (mutated(kMutGetCurrentConfig)) config.skin += 1;
    }

    bool LoadModel(void* studioHdr, void* vtxData, StudioHardwareData* hw) override {
        mark(S_LoadModel);
        MdlView mdl;
        VtxView vtx;
        VvdView vvd;
        const void* vvdBytes = dataCache_ ? callSlot<void*>(dataCache_, kDataCacheCacheVertexData, studioHdr) : nullptr;
        if (!studioHdr || !vtxData || !vvdBytes) return false;
        const size_t mdlBytes = static_cast<const MdlHeader*>(studioHdr)->length;
        if (!mdl.open(studioHdr, mdlBytes, nullptr) || !vtx.open(vtxData, ByteView::kUnbounded, nullptr) ||
            !vvd.open(vvdBytes, ByteView::kUnbounded, nullptr))
            return false;

        std::vector<StudioLodData>& lods = lodStorage_[hw];
        lods.assign(static_cast<size_t>(vtx.header().numLods) + (mutated(kMutLoadModelLods) ? 1 : 0), StudioLodData{});
        std::vector<Material*>& materials = materialStorage_[hw];
        materials.clear();
        for (int t = 0; t < mdl.header().numTextures; ++t) materials.push_back(materials_->find(mdl.textureName(t) ? mdl.textureName(t) : ""));
        const VtxBodyPart* bodyPart = vtx.bodyPart(0);
        const VtxModel* model = bodyPart ? vtx.model(*bodyPart, 0) : nullptr;
        for (size_t l = 0; l < lods.size(); ++l) {
            const VtxModelLod* lod = model ? vtx.lod(*model, static_cast<int>(l)) : nullptr;
            lods[l].switchPoint = lod ? lod->switchPoint : 0.0f;
            if (mutated(kMutLoadModelSwitchPoint) && l == 0) lods[l].switchPoint += 1.0f;
            lods[l].numMaterials = static_cast<int>(materials.size());
            lods[l].materials = reinterpret_cast<void**>(materials.data());
            lods[l].decalBoneCount = mdl.header().numBones;
        }
        int meshes = 0;
        MdlStats stats;
        mdl.validate(&stats);
        meshes = stats.meshes;
        hw->numLods = static_cast<int>(lods.size());
        hw->lods = lods.data();
        hw->numStudioMeshes = meshes;
        loaded_.push_back(studioHdr);
        return true;
    }
    void UnloadModel(StudioHardwareData* hw) override {
        mark(S_UnloadModel);
        lodStorage_.erase(hw);
        materialStorage_.erase(hw);
        *hw = StudioHardwareData{};
    }
    void RefreshStudioHdr(void*, StudioHardwareData*) override { mark(S_RefreshStudioHdr); }

    void SetEyeViewTarget(const void*, int body, const Vec3& target) override { mark(S_SetEyeViewTarget); state_ += body + target.x; }
    int GetNumAmbientLightSamples() override { mark(S_GetNumAmbientLightSamples); return mutated(kMutGetNumAmbientSamples) ? 7 : kAmbientCubeSides; }
    const Vec3* GetAmbientLightDirections() override {
        mark(S_GetAmbientLightDirections);
        static const Vec3 directions[kAmbientCubeSides] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        static Vec3 changed[kAmbientCubeSides];
        if (!mutated(kMutAmbientDirections)) return directions;
        std::copy(std::begin(directions), std::end(directions), changed);
        changed[3].y = -0.5f;
        return changed;
    }
    void SetAmbientLightColorsVec3(const Vec3* colors) override {
        mark(S_SetAmbientLightColorsVec3);
        for (int k = 0; k < kAmbientCubeSides; ++k) ambient_[k] = {colors[k].x, colors[k].y, colors[k].z, 1.0f};
    }
    void SetAmbientLightColorsVec4(const Vec4* colors) override {
        mark(S_SetAmbientLightColorsVec4);
        std::copy(colors, colors + kAmbientCubeSides, ambient_);
    }
    void SetLocalLights(int count, const LightDesc* lights) override { mark(S_SetLocalLights); lightCount_ = count; if (lights && count > 0) lights_[0] = lights[0]; }
    void SetViewState(const Vec3& origin, const Vec3&, const Vec3&, const Vec3&) override { mark(S_SetViewState); state_ += origin.x; }
    void LockFlexWeights(int count, float** weights, float** delayed) override {
        mark(S_LockFlexWeights);
        flexBuffer_.assign(static_cast<size_t>(std::max(count, 1)), 0.0f);
        if (weights) *weights = mutated(kMutLockFlexWeightsNull) ? nullptr : flexBuffer_.data();
        if (delayed) *delayed = flexBuffer_.data();
    }
    void UnlockFlexWeights() override { mark(S_UnlockFlexWeights); }
    Matrix3x4* LockBoneMatrices(int count) override {
        mark(S_LockBoneMatrices);
        boneBuffer_.assign(static_cast<size_t>(std::max(count, 1)) * 12, 0.0f);
        return mutated(kMutLockBoneMatricesNull) ? nullptr : reinterpret_cast<Matrix3x4*>(boneBuffer_.data());
    }
    void UnlockBoneMatrices() override { mark(S_UnlockBoneMatrices); }

    int GetNumLods(const StudioHardwareData& hw) const override { mark(S_GetNumLods); return hw.numLods + (mutated(kMutGetNumLods) ? 1 : 0); }
    float GetLodSwitchValue(const StudioHardwareData& hw, int lod) const override {
        mark(S_GetLodSwitchValue);
        return hw.lods[lod].switchPoint + (mutated(kMutGetLodSwitchValue) ? 0.25f : 0.0f);
    }
    void SetLodSwitchValue(StudioHardwareData& hw, int lod, float value) override { mark(S_SetLodSwitchValue); hw.lods[lod].switchPoint = value; }
    void SetColorModulation(const float* color) override { mark(S_SetColorModulation); color_[0] = color[0]; color_[1] = color[1]; color_[2] = color[2]; }
    void SetAlphaModulation(float alpha) override { mark(S_SetAlphaModulation); alpha_ = alpha; }

    void DrawModel(DrawModelResults* results, const DrawModelInfo& info, Matrix3x4*, float*, float*, const Vec3& origin, int flags) override {
        mark(S_DrawModel);
        if (results) *results = DrawModelResults{};
        const int lod = chooseLod(info, origin.x, mutated(kMutDrawModelLod));
        if (lod < 0) return;
        const_cast<DrawModelInfo&>(info).lod = lod;
        if (results) {
            results->lodUsed = lod + (mutated(kMutDrawModelResultsLod) ? 1 : 0);
            const float metric = 100.0f / static_cast<float>(1 + lod);
            memcpy(&results->lodMetricBits, &metric, sizeof metric);
        }
        state_ += static_cast<float>(flags);
    }
    void DrawModelStaticProp(const DrawModelInfo& info, const Matrix3x4&, int) override {
        mark(S_DrawModelStaticProp);
        const int lod = chooseLod(info, 0.0f, mutated(kMutStaticPropLod));
        if (lod >= 0) const_cast<DrawModelInfo&>(info).lod = lod;
    }
    void DrawStaticPropDecals(const DrawModelInfo& info, const Matrix3x4&) override {
        mark(S_DrawStaticPropDecals);
        const int lod = chooseLod(info, 1.0f, mutated(kMutDecalsLod));
        if (lod >= 0) const_cast<DrawModelInfo&>(info).lod = lod;
    }
    void DrawStaticPropShadows(const DrawModelInfo& info, const Matrix3x4&, int) override {
        mark(S_DrawStaticPropShadows);
        const int lod = chooseLod(info, 2.0f, mutated(kMutShadowsLod));
        if (lod >= 0) const_cast<DrawModelInfo&>(info).lod = lod;
    }
    void ForcedMaterialOverride(Material* material, OverrideType type) override { mark(S_ForcedMaterialOverride); override_ = material; overrideType_ = type; }

    DecalHandle CreateDecalList(StudioHardwareData*) override {
        mark(S_CreateDecalList);
        decalLists_.emplace_back();
        return mutated(kMutCreateDecalListNull) ? nullptr : &decalLists_.back();
    }
    void DestroyDecalList(DecalHandle) override { mark(S_DestroyDecalList); }
    void AddDecal(DecalHandle, void*, Matrix3x4*, const void*, const Vec3& up, Material*, float radius, int, bool, int) override {
        mark(S_AddDecal);
        state_ += up.x + radius;
    }
    void ComputeLighting(const Vec3* ambient, int lightCount, LightDesc*, const Vec3& point, const Vec3& normal, Vec3& lighting) override {
        mark(S_ComputeLighting);
        lighting = shade(ambient, lightCount, point, normal, 0.0f);
        if (mutated(kMutComputeLighting)) lighting.x += 0.5f;
    }
    void ComputeLightingConstDirectional(const Vec3* ambient, int lightCount, LightDesc*, const Vec3& point, const Vec3& normal, Vec3& lighting,
                                         float directional) override {
        mark(S_ComputeLightingConstDirectional);
        lighting = shade(ambient, lightCount, point, normal, directional);
        if (mutated(kMutComputeLightingConst)) lighting.y += 0.5f;
    }
    void AddShadow(Material*, ProxyData, FlashlightState*, Matrix4x4*, Texture*) override { mark(S_AddShadow); ++shadows_; }
    void ClearAllShadows() override { mark(S_ClearAllShadows); shadows_ = 0; }
    int ComputeModelLod(StudioHardwareData* hw, float size, float* metric) override {
        mark(S_ComputeModelLod);
        if (metric) *metric = size > 0.0f ? 100.0f / size : 0.0f;
        int lod = 0;
        while (lod + 1 < hw->numLods && size < hw->lods[lod + 1].switchPoint) ++lod;
        return lod + (mutated(kMutComputeModelLod) ? 1 : 0);
    }
    void GetPerfStats(DrawModelResults* results, const DrawModelInfo& info, UtlBuffer*) const override {
        mark(S_GetPerfStats);
        if (!results) return;
        *results = DrawModelResults{};
        results->numMaterials = info.hardwareData ? static_cast<StudioHardwareData*>(info.hardwareData)->numLods : 0;
        results->actualTriCount = info.skin * 100 + (mutated(kMutPerfStats) ? 1 : 0);
        results->materialCount = 0;
    }
    void GetTriangles(const DrawModelInfo&, Matrix3x4*, GetTrianglesOutput&) override { mark(S_GetTriangles); }
    int GetMaterialList(void* studioHdr, int count, Material** out) override {
        mark(S_GetMaterialList);
        const int available = static_cast<const MdlHeader*>(studioHdr)->numTextures + (mutated(kMutGetMaterialList) ? 1 : 0);
        MdlView mdl;
        mdl.open(studioHdr, static_cast<const MdlHeader*>(studioHdr)->length, nullptr);
        const int n = std::min(count, available);
        for (int k = 0; k < n && out; ++k) out[k] = materials_->find(mdl.textureName(k) ? mdl.textureName(k) : "");
        return n;
    }
    int GetMaterialListFromBodyAndSkin(MdlHandle studio, int skin, int, int count, Material** out) override {
        mark(S_GetMaterialListFromBodyAndSkin);
        if (studio == 0 || studio > loaded_.size()) return 0;
        const void* hdr = loaded_[studio - 1];
        MdlView mdl;
        mdl.open(hdr, static_cast<const MdlHeader*>(hdr)->length, nullptr);
        const int16_t* family = mdl.skinFamily(skin);
        const int n = std::min(count, mdl.header().numSkinRef) + (mutated(kMutGetMaterialListFromBody) ? 1 : 0);
        for (int k = 0; k < std::min(n, mdl.header().numSkinRef) && out && family; ++k)
            out[k] = materials_->find(mdl.textureName(family[k]) ? mdl.textureName(family[k]) : "");
        return n;
    }
    void DrawModelArray(const DrawModelInfo& info, int, ModelArrayInstance*, int, int) override {
        mark(S_DrawModelArray);
        const int lod = chooseLod(info, 3.0f, mutated(kMutDrawModelArrayLod));
        if (lod >= 0) const_cast<DrawModelInfo&>(info).lod = lod;
    }

    void SetModelMaterialOverride(Material* material) override { mark(S_SetModelMaterialOverride); globalOverride_ = material; }
    void ForcedMaterialOverrideByIndex(int index, Material* material, bool) override { mark(S_ForcedMaterialOverrideByIndex); if (index <= 0x1F) byIndex_[index] = material; }
    void ResetMaterialOverridesByIndex() override { mark(S_ResetMaterialOverridesByIndex); byIndex_.fill(nullptr); }
    void SetRenderMeshCount(int count) override { mark(S_SetRenderMeshCount); renderMeshCount_ = std::clamp(count, 0, 4); }
    void SetRenderMesh(int index, Mesh*, Material*, const Matrix4x4&) override { mark(S_SetRenderMesh); state_ += static_cast<float>(index); }
    ~FakeStudioRender() override { mark(S_Destructor); ++destroyed; }

private:
    HostMaterialPool* materials_;
    uint64_t mutations_;
    mutable int lastSlot_ = -1;
    void* dataCache_ = nullptr;
    StudioRenderConfig config_{};
    Vec4 ambient_[kAmbientCubeSides]{};
    LightDesc lights_[kMaxLocalLights]{};
    int lightCount_ = 0;
    float color_[3] = {1, 1, 1}, alpha_ = 1.0f, state_ = 0.0f;
    int frames_ = 0, shadows_ = 0, renderMeshCount_ = 0;
    Material* override_ = nullptr;
    Material* globalOverride_ = nullptr;
    OverrideType overrideType_ = OverrideType::Normal;
    std::array<Material*, 32> byIndex_{};
    std::vector<float> flexBuffer_, boneBuffer_;
    std::deque<std::array<uint64_t, 4>> decalLists_;
    std::vector<const void*> loaded_;
    std::unordered_map<const StudioHardwareData*, std::vector<StudioLodData>> lodStorage_;
    std::unordered_map<const StudioHardwareData*, std::vector<Material*>> materialStorage_;

    void mark(int slot) const { lastSlot_ = slot; }
    bool mutated(uint64_t bit) const { return (mutations_ & bit) != 0; }

    // The stock rule (docs/gmod-studiorender.md 4.1): -2 takes the last LOD, -1 computes from the size, others clamp.
    int chooseLod(const DrawModelInfo& info, float size, bool mutate) const {
        const StudioHardwareData* hw = static_cast<const StudioHardwareData*>(info.hardwareData);
        if (!info.studioHdr || !hw || hw->numLods <= 0 || !hw->lods) return -1;
        int lod = info.lod;
        if (lod == kLodShadow) lod = hw->numLods - 1;
        else if (lod == kLodComputed) lod = static_cast<int>(size) % hw->numLods;
        lod = std::clamp(lod, hw->rootLod, hw->numLods - 1);
        return lod + (mutate ? 1 : 0);
    }
    Vec3 shade(const Vec3* ambient, int lightCount, const Vec3& point, const Vec3& normal, float directional) const {
        Vec3 sum{};
        for (int k = 0; ambient && k < kAmbientCubeSides; ++k) { sum.x += ambient[k].x; sum.y += ambient[k].y; sum.z += ambient[k].z; }
        const float facing = point.x * normal.x + point.y * normal.y + point.z * normal.z;
        return {sum.x * 0.25f + facing + static_cast<float>(lightCount), sum.y * 0.25f + directional, sum.z * 0.25f - facing};
    }
};

}   // namespace sr::fake
