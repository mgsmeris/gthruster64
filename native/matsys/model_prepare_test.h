// Part of moduletest: what the game thread spends on a model draw outside the static prop pass, with real models and materials: as an
// entity is drawn, for a render-to-texture shadow and for a depth pass. And a number for what the shadows look like while the materials
// of the meshes that cut them change between the draws: two builds have to print the same one.
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gmod/imaterialsystem.h"
#include "../sr/gmod/istudiorender_gmod.h"

namespace parity {

class ModelPrepareTest {
public:
    ModelPrepareTest(g64ms::IMaterialSystem& system, sr::IStudioRenderGMod& studio, int width, int height)
        : system_(system), studio_(studio), width_(width), height_(height) {}

    // Between the studio renderer's BeginFrame and EndFrame, for loaded models of one bone.
    void run(std::vector<sr::DrawModelInfo> models) {
        const auto cut = std::partition(models.begin(), models.end(), [&](const sr::DrawModelInfo& info) { return !hasHoles(info); });
        time("solid", {models.begin(), cut});
        time("cut out or blended", {cut, models.end()});
        lookAtShadows({cut, models.end()});
    }

private:
    static constexpr int kPasses = 4;
    static constexpr int kRounds = 200;   // many, for the quickest to be free of what else the machine does
    static constexpr int kMostMaterials = 64;

    void draw(sr::DrawModelInfo& info) {
        sr::Matrix3x4 home = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        sr::DrawModelResults results;
        studio_.DrawModel(&results, info, &home, nullptr, nullptr, sr::Vec3{0, 0, 0}, 0);
    }
    sr::Material* shadowMaterial() { return reinterpret_cast<sr::Material*>(system_.FindMaterial("engine/shadowbuild", "Other textures", true, nullptr)); }

    // Every model's shadow twice as its material is and once after each change of it, with another model's in between.
    void lookAtShadows(std::vector<sr::DrawModelInfo> models) {
        if (models.empty()) return;
        g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
        std::vector<unsigned char> pixels(static_cast<size_t>(width_) * height_ * 4);
        uint64_t digest = 0xCBF29CE484222325ull;
        size_t shown = 0;
        const auto look = [&](sr::DrawModelInfo& info, sr::DrawModelInfo& other) {
            draw(other);
            ctx->ClearColor4ub(40, 80, 120, 255);
            ctx->ClearBuffers(true, true, false);
            draw(info);
            ctx->ReadPixels(0, 0, width_, height_, pixels.data(), IMAGE_FORMAT_RGBA8888);
            for (size_t p = 0; p < pixels.size(); p += 4) {
                uint32_t pixel;
                std::memcpy(&pixel, &pixels[p], sizeof pixel);
                shown += pixel != 0xFF785028u;
                digest = (digest ^ pixel) * 0x100000001B3ull;
            }
        };
        studio_.ForcedMaterialOverride(shadowMaterial(), sr::OverrideType::BuildShadows);
        for (size_t i = 0; i < models.size(); ++i) {
            sr::DrawModelInfo &info = models[i], &other = models[(i + 1) % models.size()];
            sr::Material* materials[kMostMaterials];
            const int count = studio_.GetMaterialList(info.studioHdr, kMostMaterials, materials);
            look(info, other);
            look(info, other);
            const auto change = [&](auto&& of) {
                for (int m = 0; m < count; ++m) of(*reinterpret_cast<g64ms::IMaterial*>(materials[m]));
                look(info, other);
            };
            const auto turnTexture = [](float angle) {
                return [angle](g64ms::IMaterial& material) {
                    bool found = false;
                    g64ms::IMaterialVar* var = material.FindVar("$basetexturetransform", &found, false);
                    const std::string text = "center .5 .5 scale 1 1 rotate " + std::to_string(angle) + " translate 0 0";
                    if (found) var->SetValueAutodetectType(text.c_str());
                };
            };
            change(turnTexture(45.0f));
            change(turnTexture(0.0f));
            change([](g64ms::IMaterial& material) { material.ColorModulate(0.5f, 1.0f, 1.0f); });
            change([](g64ms::IMaterial& material) { material.Refresh(); });
        }
        studio_.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        std::printf("  shadows of %zu models with holes: %zu pixels, digest %016llx\n", models.size(), shown, static_cast<unsigned long long>(digest));
    }

    bool hasHoles(const sr::DrawModelInfo& info) {
        sr::Material* materials[kMostMaterials];
        const int count = studio_.GetMaterialList(info.studioHdr, kMostMaterials, materials);
        return std::any_of(materials, materials + count, [](sr::Material* material) {
            auto* shown = reinterpret_cast<g64ms::IMaterial*>(material);
            return shown && (shown->IsTranslucent() || shown->IsAlphaTested());
        });
    }

    void time(const char* kind, std::vector<sr::DrawModelInfo> models) {
        if (models.empty()) return;
        sr::Material* const shadow = shadowMaterial();
        const double entity = best(models);
        studio_.ForcedMaterialOverride(shadow, sr::OverrideType::BuildShadows);
        const double shadowed = best(models);
        studio_.ForcedMaterialOverride(shadow, sr::OverrideType::DepthWrite);
        const double depth = best(models);
        studio_.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        std::printf("  draws of %zu models (%s): %.0f ns each, %.0f ns for a shadow, %.0f ns for a depth pass\n", models.size(), kind, entity, shadowed, depth);
    }

    // Nanoseconds a draw, in the quickest of some rounds.
    double best(std::vector<sr::DrawModelInfo>& models) {
        double least = 1e12;
        for (int round = 0; round < kRounds; ++round) {
            const auto start = std::chrono::steady_clock::now();
            for (int pass = 0; pass < kPasses; ++pass)
                for (sr::DrawModelInfo& info : models) draw(info);
            least = (std::min)(least, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count());
        }
        return least / kPasses / static_cast<double>(models.size());
    }

    g64ms::IMaterialSystem& system_;
    sr::IStudioRenderGMod& studio_;
    const int width_, height_;
};

}   // namespace parity
