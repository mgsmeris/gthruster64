// Recording proxy for the stock VStudioRender025 object (and the VStudioDataCache005 object it asks for).
//
//   sr::StudioProxy proxy = sr::makeStudioProxy(realObject, &recorder);
//   void* iface = &proxy;            // hand out instead of the real VStudioRender025 pointer
//
// The proxy is a 53-slot vtable of typed functions: each forwards the call with the same arguments to the real
// object, then writes one record. The record layout is the table below; sr_replay.h reads the same order.
// Arguments are recorded before the forward when the callee may change them (none do here except the results blocks),
// and results after it. Pointers to host objects (materials, meshes, headers, hardware data, decal lists) are
// written as handles; the replay maps them to its own objects.
//
//   slot  fields: arguments | results                      (h handle, i integer or bool, u float bits, s string, b bytes)
//    0    h factory | i ret
//    2    s name | h ret
//    3    - | i ret
//    1 4 5 6 21 23 40 49 and 52 (flags)   no fields except 52: i flags
//    7    h materialSystem
//    8    b config(0x38)
//    9    - | b config(0x38)
//   10    h hdr, b mdl|NULL, b vtx|NULL, h hw, i rootLodIn | i ret, i rootLod, i numLods, i numStudioMeshes,
//         per LOD: u switchPoint, i numMaterials, i decalBoneCount, then numMaterials x h material
//   11    h hw
//   12    h hdr, h hw
//   13    h hdr, i body, b vec3
//   14    - | i ret
//   15    - | b 6 x vec3
//   16 17 b 6 x vec3 / 6 x vec4
//   18    i n, b n x LightDesc
//   19    b 4 x vec3
//   20    i n, i pp, i ppDelayed | i *pp, i *ppDelayed        (non-null flags)
//   22    i n | i ret(non-null)
//   24    h hw | i ret
//   25    h hw, i lod | u ret
//   26    h hw, i lod, u value
//   27    b 3 floats           28  u alpha
//   29    info block, i boneCount, b bones|NULL, i flexCount, b flex|NULL, b flexDelayed|NULL, b origin, i flags
//         | i lodOut, b results prefix|NULL, i resultMaterialCount
//   30 31 32   info block, b matrix, [i flags]  | i lodOut
//   33    h material, i type
//   34    h hw | h ret         35  h list
//   36    h list, h hdr, i boneCount, b bones|NULL, b ray, b up, h material, u radius, i body, i noPokethru, i maxLod
//   37 38 i ambient, b ambient|NULL, i lightCount, b lights, b point, b normal, [u directionalAmount] | b lighting
//   39    h material, h proxyData, b flashlight|NULL, b worldToTexture|NULL, h depthTexture
//   41    h hw, u size, i metric | i ret, u metric
//   42    i results, info block, i spew | b results prefix|NULL, i resultMaterialCount
//   43    info block, i bones
//   44    h hdr, i count, i pp | i ret, ret x h material (at most count)
//   45    u handle, i skin, i body, i count, i pp | i ret, ret x h material (at most count)
//   46    info block, i arrayCount, i stride, b instances|NULL, i flags | i lodOut
//   47    h material           48  i index, h material, i flag
//   50    i count              51  i index, h mesh, h material, b matrix(64)
//   info block: h hdr, h hw, h decals, i hasEntity, i hasColorMeshes, b DrawModelInfo with those pointers zeroed
//
// Data cache (iface 1): 5  h hdr | i ret     6  h hdr | h ret, b vvd|NULL (bytes on the first sight of a header)
#pragma once
#include "sr_trace.h"

#include <cstring>

namespace sr {

template <class R, class... A>
R callSlot(void* object, int slot, A... arguments) {
    using F = R (*)(void*, A...);
    return reinterpret_cast<F>((*reinterpret_cast<void***>(object))[slot])(object, arguments...);
}

struct StudioProxy {
    void** vptr;            // +0
    void* reserved;         // +8: keeps the layout of the conformance proxy (real object at +16)
    void* real;             // +16
    Recorder* recorder;     // +24
};
static_assert(offsetof(StudioProxy, real) == 16, "same shape as conform::Proxy");

namespace px {

using conform::Rec;

inline StudioProxy* self(void* object) { return static_cast<StudioProxy*>(object); }
inline Rec begin(StudioProxy* p, int slot, uint64_t* sequence) {
    *sequence = p->recorder->writer().begin();
    return Rec(*sequence, traceCode(kIfaceStudioRender, slot));
}
inline void commit(StudioProxy* p, Rec& record) { p->recorder->writer().commit(record); }

inline Rec& putInfoBlock(Rec& r, const DrawModelInfo& info) {
    const std::string scrubbed = scrubbedInfo(info);
    return r.h(info.studioHdr).h(info.hardwareData).h(info.decals).i(info.clientEntity != nullptr).i(info.colorMeshes != nullptr)
            .b(scrubbed.data(), scrubbed.size());
}
inline Rec& putResultsPrefix(Rec& r, const DrawModelResults* results) {
    r.b(results, results ? kResultsPrefixBytes : 0);
    return r.i(results ? results->materialCount : 0);
}
inline Rec& putMaterialList(Rec& r, int returned, int capacity, Material** list) {
    const int n = list ? std::clamp(returned, 0, std::min(capacity, kMaxTracedMaterials)) : 0;
    for (int k = 0; k < n; ++k) r.h(list[k]);
    return r;
}

// --- IAppSystem
inline bool Connect(void* s, CreateInterfaceFn factory) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_Connect, &q);
    const bool ret = callSlot<bool>(p->real, S_Connect, factory);
    c.h(reinterpret_cast<const void*>(factory)).i(ret); commit(p, c); return ret;
}
inline void Disconnect(void* s) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_Disconnect, &q);
    commit(p, c); callSlot<void>(p->real, S_Disconnect);
}
inline void* QueryInterface(void* s, const char* name) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_QueryInterface, &q);
    void* ret = callSlot<void*>(p->real, S_QueryInterface, name);
    c.s(name).h(ret); commit(p, c); return ret;
}
inline int Init(void* s) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_Init, &q);
    const int ret = callSlot<int>(p->real, S_Init);
    c.i(ret); commit(p, c); return ret;
}
inline void Shutdown(void* s) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_Shutdown, &q);
    commit(p, c); callSlot<void>(p->real, S_Shutdown);
}

// --- frame, config
inline void BeginFrame(void* s) { StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_BeginFrame, &q); callSlot<void>(p->real, S_BeginFrame); commit(p, c); }
inline void EndFrame(void* s) { StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_EndFrame, &q); callSlot<void>(p->real, S_EndFrame); commit(p, c); }
inline void MatStub(void* s, MaterialSystem* matsys) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_MatStub, &q);
    callSlot<void>(p->real, S_MatStub, matsys); c.h(matsys); commit(p, c);
}
inline void UpdateConfig(void* s, const StudioRenderConfig& config) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_UpdateConfig, &q);
    c.b(&config, sizeof config); callSlot<void>(p->real, S_UpdateConfig, &config); commit(p, c);
}
inline void GetCurrentConfig(void* s, StudioRenderConfig& config) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetCurrentConfig, &q);
    callSlot<void>(p->real, S_GetCurrentConfig, &config); c.b(&config, sizeof config); commit(p, c);
}

// --- model build
inline bool LoadModel(void* s, void* hdr, void* vtx, StudioHardwareData* hw) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_LoadModel, &q);
    const bool first = hdr && p->recorder->firstSight(hdr);
    c.h(hdr);
    c.b(first ? hdr : nullptr, first ? static_cast<size_t>(static_cast<const MdlHeader*>(hdr)->length) : 0);
    size_t vtxBytes = 0;
    if (first && vtx) {
        MdlView mdl;
        VtxView view;
        if (mdl.open(hdr, static_cast<size_t>(static_cast<const MdlHeader*>(hdr)->length), nullptr) && view.open(vtx, ByteView::kUnbounded, mdl, nullptr))
            vtxBytes = view.extent();
    }
    c.b(first && vtxBytes ? vtx : nullptr, vtxBytes);
    c.h(hw).i(hw ? hw->rootLod : 0);
    const bool ret = callSlot<bool>(p->real, S_LoadModel, hdr, vtx, hw);
    const StudioHardwareData none{};
    const StudioHardwareData& built = hw ? *hw : none;
    c.i(ret).i(built.rootLod).i(built.numLods).i(built.numStudioMeshes);
    const int lods = std::clamp(built.numLods, 0, kMaxTracedLods);
    for (int l = 0; l < lods && built.lods; ++l) {
        const StudioLodData& lod = built.lods[l];
        c.u(floatBits(lod.switchPoint)).i(lod.numMaterials).i(lod.decalBoneCount);
        for (int m = 0; m < std::clamp(lod.numMaterials, 0, kMaxTracedMaterials) && lod.materials; ++m) c.h(lod.materials[m]);
    }
    commit(p, c); return ret;
}
inline void UnloadModel(void* s, StudioHardwareData* hw) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_UnloadModel, &q);
    c.h(hw); commit(p, c); callSlot<void>(p->real, S_UnloadModel, hw);
}
inline void RefreshStudioHdr(void* s, void* hdr, StudioHardwareData* hw) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_RefreshStudioHdr, &q);
    callSlot<void>(p->real, S_RefreshStudioHdr, hdr, hw); c.h(hdr).h(hw); commit(p, c);
}

// --- view and lighting state
inline void SetEyeViewTarget(void* s, const void* hdr, int body, const Vec3& target) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetEyeViewTarget, &q);
    callSlot<void>(p->real, S_SetEyeViewTarget, hdr, body, &target); c.h(hdr).i(body).b(&target, kVec3Bytes); commit(p, c);
}
inline int GetNumAmbientLightSamples(void* s) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetNumAmbientLightSamples, &q);
    const int ret = callSlot<int>(p->real, S_GetNumAmbientLightSamples); c.i(ret); commit(p, c); return ret;
}
inline const Vec3* GetAmbientLightDirections(void* s) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetAmbientLightDirections, &q);
    const Vec3* ret = callSlot<const Vec3*>(p->real, S_GetAmbientLightDirections); c.b(ret, ret ? kAmbientCubeVec3Bytes : 0); commit(p, c); return ret;
}
inline void SetAmbientLightColorsVec3(void* s, const Vec3* colors) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetAmbientLightColorsVec3, &q);
    c.b(colors, kAmbientCubeVec3Bytes); callSlot<void>(p->real, S_SetAmbientLightColorsVec3, colors); commit(p, c);
}
inline void SetAmbientLightColorsVec4(void* s, const Vec4* colors) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetAmbientLightColorsVec4, &q);
    c.b(colors, kAmbientCubeVec4Bytes); callSlot<void>(p->real, S_SetAmbientLightColorsVec4, colors); commit(p, c);
}
inline void SetLocalLights(void* s, int count, const LightDesc* lights) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetLocalLights, &q);
    c.i(count).b(lights, lights ? static_cast<size_t>(std::clamp(count, 0, kMaxTracedLocalLights)) * sizeof(LightDesc) : 0);
    callSlot<void>(p->real, S_SetLocalLights, count, lights); commit(p, c);
}
inline void SetViewState(void* s, const Vec3& origin, const Vec3& right, const Vec3& up, const Vec3& planeNormal) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetViewState, &q);
    const Vec3 state[4] = {origin, right, up, planeNormal};
    c.b(state, sizeof state); callSlot<void>(p->real, S_SetViewState, &origin, &right, &up, &planeNormal); commit(p, c);
}
inline void LockFlexWeights(void* s, int count, float** weights, float** delayedWeights) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_LockFlexWeights, &q);
    c.i(count).i(weights != nullptr).i(delayedWeights != nullptr);
    callSlot<void>(p->real, S_LockFlexWeights, count, weights, delayedWeights);
    c.i(weights && *weights).i(delayedWeights && *delayedWeights); commit(p, c);
}
inline void UnlockFlexWeights(void* s) { StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_UnlockFlexWeights, &q); callSlot<void>(p->real, S_UnlockFlexWeights); commit(p, c); }
inline Matrix3x4* LockBoneMatrices(void* s, int count) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_LockBoneMatrices, &q);
    Matrix3x4* ret = callSlot<Matrix3x4*>(p->real, S_LockBoneMatrices, count); c.i(count).i(ret != nullptr); commit(p, c); return ret;
}
inline void UnlockBoneMatrices(void* s) { StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_UnlockBoneMatrices, &q); callSlot<void>(p->real, S_UnlockBoneMatrices); commit(p, c); }

// --- LOD
inline int GetNumLods(void* s, const StudioHardwareData& hw) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetNumLods, &q);
    const int ret = callSlot<int>(p->real, S_GetNumLods, &hw); c.h(&hw).i(ret); commit(p, c); return ret;
}
inline float GetLodSwitchValue(void* s, const StudioHardwareData& hw, int lod) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetLodSwitchValue, &q);
    const float ret = callSlot<float>(p->real, S_GetLodSwitchValue, &hw, lod); c.h(&hw).i(lod).u(floatBits(ret)); commit(p, c); return ret;
}
inline void SetLodSwitchValue(void* s, StudioHardwareData& hw, int lod, float value) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetLodSwitchValue, &q);
    callSlot<void>(p->real, S_SetLodSwitchValue, &hw, lod, value); c.h(&hw).i(lod).u(floatBits(value)); commit(p, c);
}
inline void SetColorModulation(void* s, const float* color) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetColorModulation, &q);
    c.b(color, 3 * sizeof(float)); callSlot<void>(p->real, S_SetColorModulation, color); commit(p, c);
}
inline void SetAlphaModulation(void* s, float alpha) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetAlphaModulation, &q);
    c.u(floatBits(alpha)); callSlot<void>(p->real, S_SetAlphaModulation, alpha); commit(p, c);
}

// --- drawing
inline void DrawModel(void* s, DrawModelResults* results, const DrawModelInfo& info, Matrix3x4* bones, float* flex,
                      float* flexDelayed, const Vec3& origin, int flags) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_DrawModel, &q);
    const int boneCount = headerBoneCount(info.studioHdr);
    const int flexCount = headerFlexCount(info.studioHdr);
    c.i(results != nullptr);
    putInfoBlock(c, info);
    c.i(boneCount).b(bones, bones ? static_cast<size_t>(boneCount) * kMatrix3x4Bytes : 0)
     .i(flexCount).b(flex, flex ? static_cast<size_t>(flexCount) * sizeof(float) : 0)
     .b(flexDelayed, flexDelayed ? static_cast<size_t>(flexCount) * sizeof(float) : 0)
     .b(&origin, kVec3Bytes).i(flags);
    callSlot<void>(p->real, S_DrawModel, results, &info, bones, flex, flexDelayed, &origin, flags);
    c.i(info.lod); putResultsPrefix(c, results); commit(p, c);
}
inline void DrawModelStaticProp(void* s, const DrawModelInfo& info, const Matrix3x4& matrix, int flags) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_DrawModelStaticProp, &q);
    putInfoBlock(c, info); c.b(&matrix, kMatrix3x4Bytes).i(flags);
    callSlot<void>(p->real, S_DrawModelStaticProp, &info, &matrix, flags); c.i(info.lod); commit(p, c);
}
inline void DrawStaticPropDecals(void* s, const DrawModelInfo& info, const Matrix3x4& matrix) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_DrawStaticPropDecals, &q);
    putInfoBlock(c, info); c.b(&matrix, kMatrix3x4Bytes);
    callSlot<void>(p->real, S_DrawStaticPropDecals, &info, &matrix); c.i(info.lod); commit(p, c);
}
inline void DrawStaticPropShadows(void* s, const DrawModelInfo& info, const Matrix3x4& matrix, int flags) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_DrawStaticPropShadows, &q);
    putInfoBlock(c, info); c.b(&matrix, kMatrix3x4Bytes).i(flags);
    callSlot<void>(p->real, S_DrawStaticPropShadows, &info, &matrix, flags); c.i(info.lod); commit(p, c);
}
inline void ForcedMaterialOverride(void* s, Material* material, OverrideType type) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ForcedMaterialOverride, &q);
    c.h(material).i(static_cast<int>(type)); callSlot<void>(p->real, S_ForcedMaterialOverride, material, type); commit(p, c);
}

// --- decals and shadows
inline DecalHandle CreateDecalList(void* s, StudioHardwareData* hw) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_CreateDecalList, &q);
    DecalHandle ret = callSlot<DecalHandle>(p->real, S_CreateDecalList, hw); c.h(hw).h(ret); commit(p, c); return ret;
}
inline void DestroyDecalList(void* s, DecalHandle list) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_DestroyDecalList, &q);
    c.h(list); commit(p, c); callSlot<void>(p->real, S_DestroyDecalList, list);
}
inline void AddDecal(void* s, DecalHandle list, void* hdr, Matrix3x4* bones, const void* ray, const Vec3& up, Material* material,
                     float radius, int body, bool noPokethru, int maxLod, float scaleX, float scaleY) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_AddDecal, &q);
    const int boneCount = headerBoneCount(hdr);
    c.h(list).h(hdr).i(boneCount).b(bones, bones ? static_cast<size_t>(boneCount) * kMatrix3x4Bytes : 0)
     .b(ray, kRayBytes).b(&up, kVec3Bytes).h(material).u(floatBits(radius)).i(body).i(noPokethru).i(maxLod).u(floatBits(scaleX)).u(floatBits(scaleY));
    callSlot<void>(p->real, S_AddDecal, list, hdr, bones, ray, &up, material, radius, body, noPokethru, maxLod, scaleX, scaleY); commit(p, c);
}
inline void AddShadow(void* s, Material* material, ProxyData proxyData, FlashlightState* flashlight, Matrix4x4* worldToTexture, Texture* depth) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_AddShadow, &q);
    c.h(material).h(proxyData).b(flashlight, flashlight ? kFlashlightStateBytes : 0).b(worldToTexture, worldToTexture ? sizeof(Matrix4x4) : 0).h(depth);
    callSlot<void>(p->real, S_AddShadow, material, proxyData, flashlight, worldToTexture, depth); commit(p, c);
}
inline void ClearAllShadows(void* s) { StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ClearAllShadows, &q); callSlot<void>(p->real, S_ClearAllShadows); commit(p, c); }

// --- lighting and queries
inline void ComputeLighting(void* s, const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point, const Vec3& normal, Vec3& lighting) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ComputeLighting, &q);
    c.i(ambient != nullptr).b(ambient, ambient ? kAmbientCubeVec3Bytes : 0).i(lightCount)
     .b(lights, lights ? static_cast<size_t>(std::clamp(lightCount, 0, kMaxTracedLocalLights)) * sizeof(LightDesc) : 0)
     .b(&point, kVec3Bytes).b(&normal, kVec3Bytes);
    callSlot<void>(p->real, S_ComputeLighting, ambient, lightCount, lights, &point, &normal, &lighting); c.b(&lighting, kVec3Bytes); commit(p, c);
}
inline void ComputeLightingConstDirectional(void* s, const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point, const Vec3& normal,
                                            Vec3& lighting, float directionalAmount) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ComputeLightingConstDirectional, &q);
    c.i(ambient != nullptr).b(ambient, ambient ? kAmbientCubeVec3Bytes : 0).i(lightCount)
     .b(lights, lights ? static_cast<size_t>(std::clamp(lightCount, 0, kMaxTracedLocalLights)) * sizeof(LightDesc) : 0)
     .b(&point, kVec3Bytes).b(&normal, kVec3Bytes).u(floatBits(directionalAmount));
    callSlot<void>(p->real, S_ComputeLightingConstDirectional, ambient, lightCount, lights, &point, &normal, &lighting, directionalAmount);
    c.b(&lighting, kVec3Bytes); commit(p, c);
}
inline int ComputeModelLod(void* s, StudioHardwareData* hw, float size, float* metric) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ComputeModelLod, &q);
    const int ret = callSlot<int>(p->real, S_ComputeModelLod, hw, size, metric);
    c.h(hw).u(floatBits(size)).i(metric != nullptr).i(ret).u(metric ? floatBits(*metric) : 0); commit(p, c); return ret;
}
inline void GetPerfStats(void* s, DrawModelResults* results, const DrawModelInfo& info, UtlBuffer* spew) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetPerfStats, &q);
    c.i(results != nullptr); putInfoBlock(c, info); c.i(spew != nullptr);
    callSlot<void>(p->real, S_GetPerfStats, results, &info, spew); putResultsPrefix(c, results); commit(p, c);
}
inline void GetTriangles(void* s, const DrawModelInfo& info, Matrix3x4* bones, GetTrianglesOutput& out) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetTriangles, &q);
    putInfoBlock(c, info); c.i(bones != nullptr);
    callSlot<void>(p->real, S_GetTriangles, &info, bones, &out); commit(p, c);
}
inline int GetMaterialList(void* s, void* hdr, int count, Material** list) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetMaterialList, &q);
    c.h(hdr).i(count).i(list != nullptr);
    const int ret = callSlot<int>(p->real, S_GetMaterialList, hdr, count, list); c.i(ret); putMaterialList(c, ret, count, list); commit(p, c); return ret;
}
inline int GetMaterialListFromBodyAndSkin(void* s, MdlHandle studio, int skin, int body, int count, Material** list) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_GetMaterialListFromBodyAndSkin, &q);
    c.u(studio).i(skin).i(body).i(count).i(list != nullptr);
    const int ret = callSlot<int>(p->real, S_GetMaterialListFromBodyAndSkin, studio, skin, body, count, list);
    c.i(ret); putMaterialList(c, ret, count, list); commit(p, c); return ret;
}
inline void DrawModelArray(void* s, const DrawModelInfo& info, int arrayCount, ModelArrayInstance* instances, int stride, int flags) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_DrawModelArray, &q);
    const size_t perInstance = static_cast<size_t>(std::max(stride, static_cast<int>(sizeof(ModelArrayInstance))));
    putInfoBlock(c, info);
    c.i(arrayCount).i(stride).b(instances, instances ? static_cast<size_t>(std::clamp(arrayCount, 0, kMaxTracedArrayCount)) * perInstance : 0).i(flags);
    callSlot<void>(p->real, S_DrawModelArray, &info, arrayCount, instances, stride, flags); c.i(info.lod); commit(p, c);
}

// --- GMod only
inline void SetModelMaterialOverride(void* s, Material* material) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetModelMaterialOverride, &q);
    c.h(material); callSlot<void>(p->real, S_SetModelMaterialOverride, material); commit(p, c);
}
inline void ForcedMaterialOverrideByIndex(void* s, int index, Material* material, bool flag) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ForcedMaterialOverrideByIndex, &q);
    c.i(index).h(material).i(flag); callSlot<void>(p->real, S_ForcedMaterialOverrideByIndex, index, material, flag); commit(p, c);
}
inline void ResetMaterialOverridesByIndex(void* s) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_ResetMaterialOverridesByIndex, &q);
    callSlot<void>(p->real, S_ResetMaterialOverridesByIndex); commit(p, c);
}
inline void SetRenderMeshCount(void* s, int count) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetRenderMeshCount, &q);
    c.i(count); callSlot<void>(p->real, S_SetRenderMeshCount, count); commit(p, c);
}
inline void SetRenderMesh(void* s, int index, Mesh* mesh, Material* material, const Matrix4x4& matrix) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_SetRenderMesh, &q);
    c.i(index).h(mesh).h(material).b(&matrix, sizeof matrix); callSlot<void>(p->real, S_SetRenderMesh, index, mesh, material, &matrix); commit(p, c);
}
inline void Destructor(void* s, unsigned flags) {
    StudioProxy* p = self(s); uint64_t q; Rec c = begin(p, S_Destructor, &q);
    c.i(flags); commit(p, c); callSlot<void>(p->real, S_Destructor, flags);
}

}   // namespace px

// The proxy's vtable: one typed function per slot.
struct StudioProxyVtable {
    void* slots[kStudioRenderSlotCount];

    StudioProxyVtable() {
        using namespace px;
        void** t = slots;
        t[S_Connect] = (void*)&Connect;   t[S_Disconnect] = (void*)&Disconnect;   t[S_QueryInterface] = (void*)&QueryInterface;
        t[S_Init] = (void*)&Init;         t[S_Shutdown] = (void*)&Shutdown;       t[S_BeginFrame] = (void*)&BeginFrame;
        t[S_EndFrame] = (void*)&EndFrame; t[S_MatStub] = (void*)&MatStub;         t[S_UpdateConfig] = (void*)&UpdateConfig;
        t[S_GetCurrentConfig] = (void*)&GetCurrentConfig;   t[S_LoadModel] = (void*)&LoadModel;
        t[S_UnloadModel] = (void*)&UnloadModel;             t[S_RefreshStudioHdr] = (void*)&RefreshStudioHdr;
        t[S_SetEyeViewTarget] = (void*)&SetEyeViewTarget;   t[S_GetNumAmbientLightSamples] = (void*)&GetNumAmbientLightSamples;
        t[S_GetAmbientLightDirections] = (void*)&GetAmbientLightDirections;
        t[S_SetAmbientLightColorsVec3] = (void*)&SetAmbientLightColorsVec3;
        t[S_SetAmbientLightColorsVec4] = (void*)&SetAmbientLightColorsVec4;
        t[S_SetLocalLights] = (void*)&SetLocalLights;       t[S_SetViewState] = (void*)&SetViewState;
        t[S_LockFlexWeights] = (void*)&LockFlexWeights;     t[S_UnlockFlexWeights] = (void*)&UnlockFlexWeights;
        t[S_LockBoneMatrices] = (void*)&LockBoneMatrices;   t[S_UnlockBoneMatrices] = (void*)&UnlockBoneMatrices;
        t[S_GetNumLods] = (void*)&GetNumLods;               t[S_GetLodSwitchValue] = (void*)&GetLodSwitchValue;
        t[S_SetLodSwitchValue] = (void*)&SetLodSwitchValue; t[S_SetColorModulation] = (void*)&SetColorModulation;
        t[S_SetAlphaModulation] = (void*)&SetAlphaModulation;   t[S_DrawModel] = (void*)&DrawModel;
        t[S_DrawModelStaticProp] = (void*)&DrawModelStaticProp; t[S_DrawStaticPropDecals] = (void*)&DrawStaticPropDecals;
        t[S_DrawStaticPropShadows] = (void*)&DrawStaticPropShadows;
        t[S_ForcedMaterialOverride] = (void*)&ForcedMaterialOverride;
        t[S_CreateDecalList] = (void*)&CreateDecalList;     t[S_DestroyDecalList] = (void*)&DestroyDecalList;
        t[S_AddDecal] = (void*)&AddDecal;                   t[S_ComputeLighting] = (void*)&ComputeLighting;
        t[S_ComputeLightingConstDirectional] = (void*)&ComputeLightingConstDirectional;
        t[S_AddShadow] = (void*)&AddShadow;                 t[S_ClearAllShadows] = (void*)&ClearAllShadows;
        t[S_ComputeModelLod] = (void*)&ComputeModelLod;     t[S_GetPerfStats] = (void*)&GetPerfStats;
        t[S_GetTriangles] = (void*)&GetTriangles;           t[S_GetMaterialList] = (void*)&GetMaterialList;
        t[S_GetMaterialListFromBodyAndSkin] = (void*)&GetMaterialListFromBodyAndSkin;
        t[S_DrawModelArray] = (void*)&DrawModelArray;
        t[S_SetModelMaterialOverride] = (void*)&SetModelMaterialOverride;
        t[S_ForcedMaterialOverrideByIndex] = (void*)&ForcedMaterialOverrideByIndex;
        t[S_ResetMaterialOverridesByIndex] = (void*)&ResetMaterialOverridesByIndex;
        t[S_SetRenderMeshCount] = (void*)&SetRenderMeshCount;   t[S_SetRenderMesh] = (void*)&SetRenderMesh;
        t[S_Destructor] = (void*)&Destructor;
    }
};

// The recorder must outlive the proxy; the proxy never owns the real object.
inline StudioProxy makeStudioProxy(void* real, Recorder* recorder) {
    static StudioProxyVtable vtable;
    return StudioProxy{vtable.slots, nullptr, real, recorder};
}

// ---------------------------------------------------------------------------------------------------------------
// VStudioDataCache005: the one interface the stock DLL calls out to for model data (CacheVertexData). The real object
// is the engine's data cache; its answers are recorded so a replay can serve the same vertex file to a candidate.

struct DataCacheProxy {
    void** vptr;
    void* reserved;
    void* real;
    Recorder* recorder;
};
static_assert(offsetof(DataCacheProxy, real) == 16, "same shape as StudioProxy");

namespace dcx {

using conform::Rec;
inline DataCacheProxy* self(void* object) { return static_cast<DataCacheProxy*>(object); }

inline bool Connect(void* s, CreateInterfaceFn factory) { return callSlot<bool>(self(s)->real, 0, factory); }
inline void Disconnect(void* s) { callSlot<void>(self(s)->real, 1); }
inline void* QueryInterface(void* s, const char* name) { return callSlot<void*>(self(s)->real, 2, name); }
inline int Init(void* s) { return callSlot<int>(self(s)->real, 3); }
inline void Shutdown(void* s) { callSlot<void>(self(s)->real, 4); }

inline bool VerifyHeaders(void* s, void* hdr) {
    DataCacheProxy* p = self(s);
    const uint64_t q = p->recorder->writer().begin();
    const bool ret = callSlot<bool>(p->real, kDataCacheVerifyHeaders, hdr);
    Rec c(q, traceCode(kIfaceDataCache, kDataCacheVerifyHeaders)); c.h(hdr).i(ret);
    p->recorder->writer().commit(c); return ret;
}
inline void* CacheVertexData(void* s, void* hdr) {
    DataCacheProxy* p = self(s);
    const uint64_t q = p->recorder->writer().begin();
    void* vvd = callSlot<void*>(p->real, kDataCacheCacheVertexData, hdr);
    size_t bytes = 0;
    VvdView view;
    if (vvd && p->recorder->firstSight(vvd) && view.open(vvd, ByteView::kUnbounded, nullptr)) bytes = view.extent();
    Rec c(q, traceCode(kIfaceDataCache, kDataCacheCacheVertexData)); c.h(hdr).h(vvd).b(bytes ? vvd : nullptr, bytes);
    p->recorder->writer().commit(c); return vvd;
}

}   // namespace dcx

struct DataCacheProxyVtable {
    void* slots[kDataCacheSlotCount];
    DataCacheProxyVtable() {
        slots[0] = (void*)&dcx::Connect; slots[1] = (void*)&dcx::Disconnect; slots[2] = (void*)&dcx::QueryInterface;
        slots[3] = (void*)&dcx::Init;    slots[4] = (void*)&dcx::Shutdown;
        slots[kDataCacheVerifyHeaders] = (void*)&dcx::VerifyHeaders;
        slots[kDataCacheCacheVertexData] = (void*)&dcx::CacheVertexData;
    }
};

inline DataCacheProxy makeDataCacheProxy(void* real, Recorder* recorder) {
    static DataCacheProxyVtable vtable;
    return DataCacheProxy{vtable.slots, nullptr, real, recorder};
}

}   // namespace sr
