// Part of moduletest: what $color and $alpha of a model's materials hold after a draw, as Lua reads them (IMaterial:GetVector,
// GetFloat, GetKeyValues). The rules are stock's (studiorender.dll 0x45F0); the test runs the same over the game's DLLs, which
// must keep them too.
#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "gmod/imaterialsystem.h"
#include "../sr/gmod/istudiorender_gmod.h"

namespace parity {

class ModelColourTest {
public:
    using Draw = std::function<void(int flags)>;

    // One model, its materials loaded. `draw` draws it with the renderer's state as it stands.
    void run(sr::IStudioRenderGMod& studio, g64ms::IMaterial& stand, const std::vector<g64ms::IMaterial*>& materials, const Draw& draw) {
        std::vector<g64ms::IMaterial*> plain;
        for (g64ms::IMaterial* material : materials)
            if (material && !material->IsErrorMaterial() && !material->HasProxy() && !material->InMaterialPage() && material->ShaderParamCount() > kAlpha) plain.push_back(material);
        if (plain.empty()) return;
        ++models_;
        for (const int flags : {0, int(sr::kDrawOpaqueOnly), int(sr::kDrawTranslucentOnly)}) {
            mark(plain);
            set(studio, kTint, kTintAlpha);
            draw(flags);
            const size_t written = count(plain, kTint, kTintAlpha);
            expect(written > 0 && written + count(plain, kMark, kMarkAlpha, true) == plain.size(), "a tinted draw leaves its colour in every material it goes through");
            if (flags == 0) written_ = written;
            expect(written == written_, "a draw that filters meshes writes the colour of the others too");
        }
        written_ = 0;
        set(studio, kWhite, 1.0f);
        draw(0);
        expect(count(plain, kTint, kTintAlpha) == 0 && count(plain, kWhite, 1.0f) > 0, "a plain draw after it leaves white");

        // The stand-in takes the colour, the model's own materials keep theirs.
        mark(plain);
        set(studio, kTint, kTintAlpha);
        studio.ForcedMaterialOverride(reinterpret_cast<sr::Material*>(&stand), sr::OverrideType::Normal);
        draw(0);
        studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        expect(count(plain, kMark, kMarkAlpha, true) == plain.size() && holds(stand, kTint, kTintAlpha), "a forced material takes the colour in place of the model's");

        // A typed one leaves full alpha in the materials behind it, and only that.
        mark(plain);
        studio.ForcedMaterialOverride(reinterpret_cast<sr::Material*>(&stand), sr::OverrideType::BuildShadows);
        draw(0);
        studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        const size_t behind = count(plain, kMark, 1.0f);
        expect(behind > 0 && behind + count(plain, kMark, kMarkAlpha, true) == plain.size(), "the materials behind a shadow build are left at full alpha");
        set(studio, kWhite, 1.0f);
    }

    size_t models() const { return models_; }
    size_t failures() const { return failures_; }
    const std::string& firstFailure() const { return first_; }
    std::string model;   // the one being drawn, for the report

private:
    static constexpr int kColor = 4, kAlpha = 5;   // every shader's parameters start alike
    static constexpr float kWhite[3] = {1, 1, 1}, kTint[3] = {0.25f, 0.5f, 0.75f}, kMark[3] = {0.125f, 0.375f, 0.625f};
    static constexpr float kTintAlpha = 0.5f;
    static constexpr int kMarkAlpha = 3;   // a whole number, so that the type tells a write too

    static void set(sr::IStudioRenderGMod& studio, const float* colour, float alpha) {
        studio.SetColorModulation(colour);
        studio.SetAlphaModulation(alpha);
    }
    static void mark(const std::vector<g64ms::IMaterial*>& materials) {
        for (g64ms::IMaterial* material : materials) {
            material->GetShaderParams()[kColor]->SetVecValue3(kMark[0], kMark[1], kMark[2]);
            material->GetShaderParams()[kAlpha]->SetIntValue(kMarkAlpha);
        }
    }
    static bool holds(g64ms::IMaterial& material, const float* colour, float alpha, bool whole = false) {
        const g64ms::IMaterialVar& c = *material.GetShaderParams()[kColor];
        const g64ms::IMaterialVar& a = *material.GetShaderParams()[kAlpha];
        const float* values = c.GetVecValueInternal();
        return c.type() == g64ms::MATERIAL_VAR_TYPE_VECTOR && c.VectorSizeInternal() == 3 && values[0] == colour[0] && values[1] == colour[1] && values[2] == colour[2] &&
               a.type() == (whole ? g64ms::MATERIAL_VAR_TYPE_INT : g64ms::MATERIAL_VAR_TYPE_FLOAT) && a.GetFloatValueInternal() == alpha;
    }
    static size_t count(const std::vector<g64ms::IMaterial*>& materials, const float* colour, float alpha, bool whole = false) {
        size_t n = 0;
        for (g64ms::IMaterial* material : materials) n += holds(*material, colour, alpha, whole);
        return n;
    }
    void expect(bool ok, const char* what) {
        if (ok) return;
        if (failures_++ == 0) first_ = model + ": " + what;
    }

    size_t models_ = 0, failures_ = 0, written_ = 0;
    std::string first_;
};

}   // namespace parity
