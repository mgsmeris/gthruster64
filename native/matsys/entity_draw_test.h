// Part of moduletest: what the game thread spends on models with bones drawn as the engine draws entities. Each has light of its own, a
// block of bones and of flexes, and its turn comes after other code had the processor's caches. And a digest of what such draws
// show, which two builds have to agree on.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <intrin.h>
#include <string>
#include <vector>

#include "KeyValues.h"
#include "gmod/imaterialsystem.h"
#include "../render/textures/gmod_interfaces.h"
#include "../sr/bone_matrix.h"
#include "../sr/bone_pose.h"
#include "../sr/gmod/istudiorender_gmod.h"
#include "../sr/lighting.h"
#include "../sr/mdl_view.h"

namespace parity {

class EntityDrawTest {
public:
    struct Entity {
        sr::DrawModelInfo info;
        std::vector<sr::BoneMatrix> bones;   // in the pose of the file
    };
    // `nextFrame` ends the frame that is open and begins another.
    EntityDrawTest(g64ms::IMaterialSystem& system, sr::IStudioRenderGMod& studio, int width, int height, std::function<void()> nextFrame)
        : system_(system), studio_(studio), width_(width), height_(height), nextFrame_(std::move(nextFrame)), others_(kOtherBytes) {}

    // Between the studio renderer's BeginFrame and EndFrame.
    void run(std::vector<Entity> entities, int frames) {
        if (entities.empty()) return;
        size_t bones = 0, meshes = 0, flexed = 0;
        for (const Entity& entity : entities) {
            const sr::MdlHeader& header = headerOf(entity);
            bones += entity.bones.size();
            meshes += static_cast<size_t>(header.numTextures);
            flexed += header.numFlexDesc > 0;
        }
        std::printf("  entities: %zu models, %.1f bones and %.1f materials each, %zu with flexes\n", entities.size(), static_cast<double>(bones) / static_cast<double>(entities.size()),
                    static_cast<double>(meshes) / static_cast<double>(entities.size()), flexed);
        time("without proxies", entities, frames);
        digest("without proxies", entities);
        giveProxies(entities);
        time("with proxies", entities, frames);
        digest("with proxies", entities);
    }

private:
    static constexpr size_t kOtherBytes = 64u << 20, kOtherPerDraw = 768u << 10;   // more than the second cache holds
    static constexpr size_t kLine = 64;
    static constexpr size_t kDrawsPerFrame = 150;   // a busy view

    struct Ticks {
        std::vector<uint64_t> state, draw, close;
    };

    static const sr::MdlHeader& headerOf(const Entity& entity) { return *static_cast<const sr::MdlHeader*>(entity.info.studioHdr); }

    void setLight(size_t number) {
        sr::Vec4 cube[6];
        for (int side = 0; side < 6; ++side) cube[side] = {0.3f + 0.01f * static_cast<float>(number % 16), 0.4f, 0.1f * static_cast<float>(side), 1.0f};
        studio_.SetAmbientLightColorsVec4(cube);
        sr::LightDesc lights[2] = {};
        for (sr::LightDesc& light : lights) {
            light.type = sr::kLightPoint;
            light.color = {0.5f, 0.5f, 0.4f};
            light.position = {100.0f + static_cast<float>(number % 8), 40.0f, 90.0f};
            light.attenuation0 = 1.0f;
        }
        studio_.SetLocalLights(2, lights);
        const float white[3] = {1, 1, 1};
        studio_.SetColorModulation(white);
        studio_.SetAlphaModulation(1.0f);
    }

    void draw(Entity& entity, size_t number, Ticks* ticks) {
        const sr::MdlHeader& header = headerOf(entity);
        const uint64_t start = __rdtsc();
        setLight(number);
        sr::Matrix3x4* bones = studio_.LockBoneMatrices(header.numBones);
        const uint64_t locked = __rdtsc();
        std::memcpy(bones, entity.bones.data(), entity.bones.size() * sizeof(sr::BoneMatrix));   // the client's bone setup, which is not measured
        const uint64_t posed = __rdtsc();
        studio_.UnlockBoneMatrices();
        float *flexes = nullptr, *delayed = nullptr;
        if (header.numFlexDesc > 0) {
            studio_.LockFlexWeights(header.numFlexDesc, &flexes, &delayed);
            for (int f = 0; f < header.numFlexDesc; ++f) flexes[f] = delayed[f] = f % 3 == 0 ? 0.6f : 0.0f;
            studio_.UnlockFlexWeights();
        }
        const uint64_t ready = __rdtsc();
        sr::DrawModelResults results;
        studio_.DrawModel(&results, entity.info, bones, flexes, delayed, sr::Vec3{0, 0, 0}, 0);
        const uint64_t end = __rdtsc();
        if (!ticks) return;
        ticks->state.back() += (locked - start) + (ready - posed);
        ticks->draw.back() += end - ready;
    }

    // What the rest of the game does between two draws: reads memory of its own.
    void otherWork() {
        for (size_t i = 0; i < kOtherPerDraw; i += kLine) sum_ += others_[at_ + i];
        at_ = (at_ + kOtherPerDraw) % (kOtherBytes - kOtherPerDraw);
    }

    void time(const char* kind, std::vector<Entity>& entities, int frames) {
        for (const bool cold : {false, true}) {
            Ticks ticks;
            for (int frame = 0; frame < frames; ++frame) {
                for (std::vector<uint64_t>* list : {&ticks.state, &ticks.draw, &ticks.close}) list->push_back(0);
                for (size_t i = 0; i < kDrawsPerFrame; ++i) {
                    if (cold) otherWork();
                    draw(entities[i % entities.size()], i, &ticks);
                }
                const uint64_t start = __rdtsc();
                nextFrame_();
                ticks.close.back() += __rdtsc() - start;
            }
            // Of a tenth of the frames, the undisturbed ones on a machine that does other work as well.
            const auto quickest = [&](std::vector<uint64_t>& list) {
                std::nth_element(list.begin(), list.begin() + static_cast<ptrdiff_t>(list.size() / 10), list.end());
                return static_cast<double>(list[list.size() / 10]) / static_cast<double>(kDrawsPerFrame) * 1000.0 / ticksPerMicrosecond();
            };
            const double state = quickest(ticks.state), drawn = quickest(ticks.draw), close = quickest(ticks.close);
            std::printf("  entities %s, %s caches: %.0f ns a draw, %.0f ns for its light and blocks, %.0f ns at the end of the frame (%zu)\n", kind, cold ? "cold" : "warm", drawn, state, close,
                        sum_ % 2);
        }
    }

    static double ticksPerMicrosecond() {
        static const double ticks = [] {
            LARGE_INTEGER frequency, from, to;
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&from);
            const uint64_t start = __rdtsc();
            do QueryPerformanceCounter(&to);
            while (to.QuadPart - from.QuadPart < frequency.QuadPart / 20);
            return static_cast<double>(__rdtsc() - start) * static_cast<double>(frequency.QuadPart) / static_cast<double>(to.QuadPart - from.QuadPart) / 1e6;
        }();
        return ticks;
    }

    // Every material of the models gets a proxy that writes its $color at each bind.
    void giveProxies(const std::vector<Entity>& entities) {
        constexpr int kMostMaterials = 64;
        std::vector<sr::Material*> done;
        for (const Entity& entity : entities) {
            sr::Material* materials[kMostMaterials];
            const int count = studio_.GetMaterialList(const_cast<void*>(static_cast<const void*>(entity.info.studioHdr)), kMostMaterials, materials);
            for (int m = 0; m < count; ++m) {
                if (!materials[m] || std::find(done.begin(), done.end(), materials[m]) != done.end()) continue;
                done.push_back(materials[m]);
                auto& material = *reinterpret_cast<g64ms::IMaterial*>(materials[m]);
                auto* tree = new ::KeyValues("VertexLitGeneric");
                g64ms::IMaterialVar* base = material.FindVar("$basetexture", nullptr, false);
                tree->SetString("$basetexture", base && base->type() == g64ms::MATERIAL_VAR_TYPE_TEXTURE ? reinterpret_cast<g64tex::gmod::ITexture*>(base->GetTextureValue())->GetName() : "vgui/white");
                tree->FindKey("Proxies", true)->FindKey("G64Count", true)->SetFloat("value", 0.0f);
                material.SetShaderAndParams(reinterpret_cast<g64ms::KeyValues*>(tree));
                material.Refresh();
            }
        }
        for (int frame = 0; frame < 30; ++frame) nextFrame_();
    }

    void digest(const char* kind, std::vector<Entity>& entities) {
        g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
        std::vector<unsigned char> pixels(static_cast<size_t>(width_) * height_ * 4);
        uint64_t value = 0xCBF29CE484222325ull;
        size_t shown = 0;
        for (size_t i = 0; i < entities.size(); ++i) {
            const sr::MdlHeader& header = headerOf(entities[i]);
            const float radius = (std::max)({header.hullMax.x - header.hullMin.x, header.hullMax.y - header.hullMin.y, header.hullMax.z - header.hullMin.z, 1.0f});
            const float middle[3] = {(header.hullMin.x + header.hullMax.x) / 2, (header.hullMin.y + header.hullMax.y) / 2, (header.hullMin.z + header.hullMax.z) / 2};
            ctx->MatrixMode(MATERIAL_PROJECTION);
            ctx->LoadIdentity();
            ctx->PerspectiveX(70.0f, static_cast<float>(width_) / static_cast<float>(height_), 1.0f, 100000.0f);
            ctx->MatrixMode(MATERIAL_VIEW);
            ctx->LoadIdentity();
            ctx->Rotate(-90, 1, 0, 0);
            ctx->Rotate(90, 0, 0, 1);
            ctx->Translate(radius * 1.5f - middle[0], -middle[1], -middle[2]);
            ctx->MatrixMode(MATERIAL_MODEL);
            ctx->LoadIdentity();
            studio_.SetViewState({middle[0] - radius * 1.5f, middle[1], middle[2]}, {0, -1, 0}, {0, 0, 1}, {1, 0, 0});
            ctx->ClearColor4ub(40, 80, 120, 255);
            ctx->ClearBuffers(true, true, false);
            draw(entities[i], i, nullptr);
            ctx->ReadPixels(0, 0, width_, height_, pixels.data(), IMAGE_FORMAT_RGBA8888);
            for (size_t p = 0; p < pixels.size(); p += 4) {
                uint32_t pixel;
                std::memcpy(&pixel, &pixels[p], sizeof pixel);
                shown += pixel != 0xFF785028u;
                value = (value ^ pixel) * 0x100000001B3ull;
            }
            nextFrame_();
        }
        std::printf("  entities %s: %zu pixels, digest %016llx\n", kind, shown, static_cast<unsigned long long>(value));
    }

    g64ms::IMaterialSystem& system_;
    sr::IStudioRenderGMod& studio_;
    const int width_, height_;
    const std::function<void()> nextFrame_;
    std::vector<unsigned char> others_;
    size_t at_ = 0, sum_ = 0;
};

}   // namespace parity
