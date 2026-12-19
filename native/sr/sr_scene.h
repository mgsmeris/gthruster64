// A scripted scene for the harness: loads a set of real models through an IStudioRenderGMod, then runs frames of random
// draws, lighting queries, decals, shadows and overrides covering every slot the replay supports. The same seed gives the
// same calls, so the scene recorded through the proxy can be rebuilt for a comparison.
#pragma once
#include "sr_fake.h"

#include <random>

namespace sr::scene {

struct Model {
    std::vector<uint8_t> mdl, vtx, vvd;
    StudioHardwareData hardware{};
    DecalHandle decalList = nullptr;
};

struct Report {
    size_t calls = 0;
    size_t wrongSlot = 0;                       // calls that did not reach the slot the scene meant
    std::array<size_t, kStudioRenderSlotCount> slotCalls{};
};

class Scene {
public:
    // `real` is the fake the interface forwards to; it reports which slot ran so a wrong slot number is caught at the call.
    Scene(IStudioRenderGMod* iface, fake::FakeStudioRender* real, uint32_t seed) : iface_(*iface), real_(*real), random_(seed) {}

    // Loads the models (one LoadModel each) and queries what the engine asks of a loaded model.
    void load(std::vector<Model>& models) {
        for (size_t m = 0; m < models.size(); ++m) {
            Model& model = models[m];
            const bool loaded = iface_.LoadModel(model.mdl.data(), model.vtx.data(), &model.hardware);
            ran(S_LoadModel);
            if (!loaded) continue;
            iface_.GetNumLods(model.hardware); ran(S_GetNumLods);
            for (int l = 0; l < model.hardware.numLods; ++l) { iface_.GetLodSwitchValue(model.hardware, l); ran(S_GetLodSwitchValue); }
            Material* materials[16] = {};
            iface_.GetMaterialList(model.mdl.data(), 16, materials); ran(S_GetMaterialList);
            iface_.GetMaterialListFromBodyAndSkin(static_cast<MdlHandle>(m + 1), 0, 0, 16, materials); ran(S_GetMaterialListFromBodyAndSkin);
            model.decalList = iface_.CreateDecalList(&model.hardware); ran(S_CreateDecalList);
        }
    }

    void frames(std::vector<Model>& models, int count) {
        StudioRenderConfig config{};
        config.maxDecalsPerModel = 64;
        config.drawEntities = 1;
        iface_.UpdateConfig(config); ran(S_UpdateConfig);
        iface_.GetCurrentConfig(config); ran(S_GetCurrentConfig);
        iface_.MatStub(reinterpret_cast<MaterialSystem*>(&config)); ran(S_MatStub);
        for (int f = 0; f < count; ++f) {
            iface_.BeginFrame(); ran(S_BeginFrame);
            frameState();
            for (Model& model : models) {
                if (!model.hardware.lods) continue;
                const int draws = 1 + static_cast<int>(random_() % 3);
                for (int d = 0; d < draws; ++d) drawOne(model);
                if (random_() % 4 == 0) decal(model);
                if (random_() % 5 == 0) lodQueries(model);
            }
            overrides();
            iface_.EndFrame(); ran(S_EndFrame);
        }
    }

    void unload(std::vector<Model>& models) {
        for (Model& model : models) {
            if (!model.hardware.lods) continue;
            iface_.DestroyDecalList(model.decalList); ran(S_DestroyDecalList);
            iface_.UnloadModel(&model.hardware); ran(S_UnloadModel);
        }
    }

    const Report& report() const { return report_; }

private:
    IStudioRenderGMod& iface_;
    fake::FakeStudioRender& real_;
    std::mt19937 random_;
    fake::HostMaterialPool pool_;     // materials the scene hands in, kept alive for the trace
    Report report_;

    void ran(int slot) {
        ++report_.calls;
        ++report_.slotCalls[slot];
        if (real_.lastSlot() != slot) ++report_.wrongSlot;
    }
    float real01() { return static_cast<float>(random_() % 2001) / 1000.0f - 1.0f; }
    Vec3 vec3() { return {real01(), real01(), real01()}; }

    void frameState() {
        Vec3 cube3[kAmbientCubeSides];
        Vec4 cube4[kAmbientCubeSides];
        for (int k = 0; k < kAmbientCubeSides; ++k) { cube3[k] = vec3(); cube4[k] = {real01(), real01(), real01(), 1.0f}; }
        if (random_() % 2) { iface_.SetAmbientLightColorsVec3(cube3); ran(S_SetAmbientLightColorsVec3); }
        else { iface_.SetAmbientLightColorsVec4(cube4); ran(S_SetAmbientLightColorsVec4); }
        iface_.GetNumAmbientLightSamples(); ran(S_GetNumAmbientLightSamples);
        iface_.GetAmbientLightDirections(); ran(S_GetAmbientLightDirections);
        LightDesc lights[kMaxLocalLights] = {};
        const int lightCount = static_cast<int>(random_() % (kMaxLocalLights + 1));
        for (int k = 0; k < lightCount; ++k) { lights[k].type = 1 + k; lights[k].color = vec3(); lights[k].position = vec3(); lights[k].range = 100.0f * (k + 1); }
        iface_.SetLocalLights(lightCount, lights); ran(S_SetLocalLights);
        iface_.SetViewState(vec3(), vec3(), vec3(), vec3()); ran(S_SetViewState);
        const float color[3] = {real01(), real01(), real01()};
        iface_.SetColorModulation(color); ran(S_SetColorModulation);
        iface_.SetAlphaModulation(0.5f + real01() * 0.25f); ran(S_SetAlphaModulation);
        Vec3 lighting{};
        iface_.ComputeLighting(cube3, lightCount, lights, vec3(), vec3(), lighting); ran(S_ComputeLighting);
        iface_.ComputeLightingConstDirectional(cube3, lightCount, lights, vec3(), vec3(), lighting, 0.5f); ran(S_ComputeLightingConstDirectional);
        iface_.ComputeLighting(nullptr, 0, nullptr, vec3(), vec3(), lighting); ran(S_ComputeLighting);
    }

    DrawModelInfo makeInfo(Model& model) {
        DrawModelInfo info{};
        info.studioHdr = model.mdl.data();
        info.hardwareData = &model.hardware;
        info.decals = random_() % 3 == 0 ? model.decalList : nullptr;
        info.skin = static_cast<int>(random_() % 3);
        info.body = static_cast<int>(random_() % 2);
        info.hitboxSet = 0;
        info.clientEntity = random_() % 2 ? &model : nullptr;
        const int lods[] = {kLodShadow, kLodComputed, 0, 1, 2, 5, 9};
        info.lod = lods[random_() % std::size(lods)];
        info.staticLighting = static_cast<uint8_t>(random_() % 2);
        for (Vec3& side : info.ambientCube) side = vec3();
        info.localLightCount = static_cast<int>(random_() % (kMaxLocalLights + 1));
        for (int k = 0; k < info.localLightCount; ++k) { info.localLights[k].type = 2; info.localLights[k].position = vec3(); }
        return info;
    }

    void drawOne(Model& model) {
        DrawModelInfo info = makeInfo(model);
        const int bones = static_cast<const MdlHeader*>(static_cast<const void*>(model.mdl.data()))->numBones;
        const int flexes = static_cast<const MdlHeader*>(static_cast<const void*>(model.mdl.data()))->numFlexDesc;
        std::vector<float> boneData(static_cast<size_t>(std::max(bones, 1)) * 12);
        for (float& value : boneData) value = real01();
        std::vector<float> flex(static_cast<size_t>(std::max(flexes, 1))), delayed(flex.size());
        for (float& value : flex) value = real01();
        Matrix3x4* matrices = reinterpret_cast<Matrix3x4*>(boneData.data());
        DrawModelResults results{};
        Matrix3x4 matrix;
        memcpy(matrix, boneData.data(), sizeof matrix);
        switch (random_() % 6) {
        case 0:
        case 1:
            iface_.DrawModel(&results, info, matrices, flexes ? flex.data() : nullptr, flexes ? delayed.data() : nullptr, vec3(), static_cast<int>(random_() % 0x100));
            ran(S_DrawModel);
            break;
        case 2: iface_.DrawModelStaticProp(info, matrix, static_cast<int>(random_() % 4)); ran(S_DrawModelStaticProp); break;
        case 3: iface_.DrawStaticPropDecals(info, matrix); ran(S_DrawStaticPropDecals); break;
        case 4: iface_.DrawStaticPropShadows(info, matrix, 1); ran(S_DrawStaticPropShadows); break;
        default: {
            ModelArrayInstance instances[3] = {};
            std::memcpy(instances[1].modelToWorld, matrix, sizeof matrix);
            iface_.DrawModelArray(info, 3, instances, sizeof(ModelArrayInstance), 0);
            ran(S_DrawModelArray);
            break;
        }
        }
        iface_.GetPerfStats(&results, info, nullptr); ran(S_GetPerfStats);
        float* weights = nullptr;
        float* delayedWeights = nullptr;
        iface_.LockFlexWeights(flexes, &weights, &delayedWeights); ran(S_LockFlexWeights);
        iface_.UnlockFlexWeights(); ran(S_UnlockFlexWeights);
        iface_.LockBoneMatrices(bones); ran(S_LockBoneMatrices);
        iface_.UnlockBoneMatrices(); ran(S_UnlockBoneMatrices);
    }

    void decal(Model& model) {
        std::array<uint8_t, kRayBytes> ray{};
        for (uint8_t& byte : ray) byte = static_cast<uint8_t>(random_());
        const int bones = static_cast<const MdlHeader*>(static_cast<const void*>(model.mdl.data()))->numBones;
        std::vector<float> boneData(static_cast<size_t>(std::max(bones, 1)) * 12, 1.0f);
        iface_.AddDecal(model.decalList, model.mdl.data(), reinterpret_cast<Matrix3x4*>(boneData.data()), ray.data(), vec3(),
                        pool_.find("decals/blood1"), 8.0f, 0, random_() % 2 != 0, kAddDecalToAllLods, 0.0f, 0.0f);
        ran(S_AddDecal);
        Matrix4x4 worldToTexture{};
        worldToTexture.m[0][0] = real01();
        std::array<uint8_t, kFlashlightStateBytes> flashlight{};
        flashlight[0] = static_cast<uint8_t>(random_());
        iface_.AddShadow(reinterpret_cast<Material*>(&model), &model, reinterpret_cast<FlashlightState*>(flashlight.data()), &worldToTexture, nullptr);
        ran(S_AddShadow);
        if (random_() % 3 == 0) { iface_.ClearAllShadows(); ran(S_ClearAllShadows); }
    }

    void lodQueries(Model& model) {
        float metric = 0;
        iface_.ComputeModelLod(&model.hardware, 1.0f + static_cast<float>(random_() % 400), &metric); ran(S_ComputeModelLod);
        iface_.ComputeModelLod(&model.hardware, 0.0f, nullptr); ran(S_ComputeModelLod);
        iface_.SetLodSwitchValue(model.hardware, 0, 400.0f + real01()); ran(S_SetLodSwitchValue);
        iface_.GetLodSwitchValue(model.hardware, 0); ran(S_GetLodSwitchValue);
        iface_.RefreshStudioHdr(model.mdl.data(), &model.hardware); ran(S_RefreshStudioHdr);
        iface_.SetEyeViewTarget(model.mdl.data(), 0, vec3()); ran(S_SetEyeViewTarget);
    }

    void overrides() {
        Material* material = pool_.find("override");
        iface_.ForcedMaterialOverride(material, OverrideType::BuildShadows); ran(S_ForcedMaterialOverride);
        iface_.ForcedMaterialOverride(nullptr, OverrideType::Normal); ran(S_ForcedMaterialOverride);
        iface_.SetModelMaterialOverride(material); ran(S_SetModelMaterialOverride);
        iface_.ForcedMaterialOverrideByIndex(3, material, true); ran(S_ForcedMaterialOverrideByIndex);
        iface_.ResetMaterialOverridesByIndex(); ran(S_ResetMaterialOverridesByIndex);
        iface_.SetRenderMeshCount(1); ran(S_SetRenderMeshCount);
        Matrix4x4 matrix{};
        matrix.m[0][0] = matrix.m[1][1] = matrix.m[2][2] = matrix.m[3][3] = 1.0f;
        iface_.SetRenderMesh(0, reinterpret_cast<Mesh*>(&matrix), material, matrix); ran(S_SetRenderMesh);
        iface_.SetRenderMeshCount(0); ran(S_SetRenderMeshCount);
    }
};

}   // namespace sr::scene
