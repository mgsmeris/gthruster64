// Part of moduletest: which proxies a model draw calls, for whom and in what order. A proxy may be Lua (matproxy.Add), so every call
// counts. A run over the game's DLLs writes them down (calls=file), a run over ours compares (callsagainst=file).
#pragma once
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "KeyValues.h"
#include "gmod/imaterialsystem.h"
#include "../render/textures/gmod_interfaces.h"
#include "../sr/gmod/istudiorender_gmod.h"

namespace parity {

// Makes a proxy for every name. "G64Alpha" writes the $alpha its key "value" gives and "G64Color" that grey, as a Lua proxy may.
class RecordedProxies final : public g64ms::IMaterialProxyFactory {
public:
    std::vector<std::string> calls;
    bool recording = false;

    g64ms::IMaterialProxy* CreateProxy(const char* name) override { return new Proxy(*this, name); }
    void DeleteProxy(g64ms::IMaterialProxy* proxy) override { proxy->Release(); }

private:
    class Proxy final : public g64ms::IMaterialProxy {
    public:
        Proxy(RecordedProxies& owner, const char* name) : owner_(owner), name_(name) {}
        bool Init(g64ms::IMaterial* material, g64ms::KeyValues* keys) override {
            material_ = material;
            if (name_ == "G64Alpha" || name_ == "G64Color") value_ = reinterpret_cast<::KeyValues*>(keys)->GetFloat("value", -1.0f);
            return true;
        }
        void OnBind(void* entity) override {
            if (value_ >= 0.0f && name_ == "G64Alpha") material_->AlphaModulate(value_);
            else if (value_ >= 0.0f) material_->ColorModulate(value_, value_, value_);
            if (!owner_.recording) return;
            char line[256];
            std::snprintf(line, sizeof line, "%s %s for %llu, alpha %.3f", material_->GetName(), name_.c_str(), reinterpret_cast<unsigned long long>(entity), material_->GetAlphaModulation());
            owner_.calls.push_back(line);
        }
        void Release() override { delete this; }
        g64ms::IMaterial* GetMaterial() override { return material_; }

    private:
        RecordedProxies& owner_;
        const std::string name_;
        g64ms::IMaterial* material_ = nullptr;
        float value_ = -1.0f;
    };
};

class ModelProxyTest {
public:
    struct Draws {
        std::function<void(int flags)> model, staticProp;
        std::function<void()> propDecals, propShadows;
        std::function<void(int count)> array;
        std::function<void(const sr::Vec3& target)> lookAt;
        std::function<void(sr::DecalHandle)> setDecals;
        std::function<void(g64ms::IMaterial& material)> addDecal;
        std::function<void(g64ms::IMaterial* material)> renderMesh;   // draws a square of this material in the model's place, null: the model again
        std::function<void(g64ms::ITexture* lightmap)> setLightmap;   // of the colour meshes the draws have; null: they have none
        std::function<std::array<int, 3>()> picture;      // what the middle of the target shows; clears it
        std::function<bool(g64ms::IMaterial& decal)> faceDecal;   // the last of the model: looks at its face and puts a decal there; false without one
        bool facesFlex = true;                            // false for a pair that makes no morphs (0x42E10)
        std::function<std::array<int, 3>()> decalPlace;   // of the white pixels: a sixteenth of how many, and their middle; clears the target
        std::function<int()> coverage;                    // the alpha there, which a shadow is written in; clears it to 0
    };

    ModelProxyTest(g64ms::IMaterialSystem& system, RecordedProxies& proxies) : system_(system), proxies_(proxies) {
        // Asked for before the first picture: ours stream in.
        reinterpret_cast<g64tex::gmod::ITexture*>(system_.FindTexture(kHoles, "Model textures", true, 0))->IncrementReferenceCount();
    }

    // One model with several materials: its own are replaced one by one, as entities' sub-materials are.
    void run(const std::string& model, sr::IStudioRenderGMod& studio, int materials, sr::DecalHandle decals, const Draws& draws) {
        if (made_.empty()) make();
        ++models_;
        line("=" + model);
        model_ = model;
        for (int turn = 0; turn < 3; ++turn) {
            for (int i = 0; i < materials && i < 32; ++i) studio.ForcedMaterialOverrideByIndex(i, asStudio(made_[static_cast<size_t>(i + turn) % made_.size()]), false);
            for (const float alpha : {1.0f, 0.75f}) {
                const float tint[3] = {alpha, alpha, 1.0f};
                studio.SetColorModulation(tint);
                studio.SetAlphaModulation(alpha);
                const std::string how = " turn " + std::to_string(turn) + (alpha < 1.0f ? " tinted" : "");
                for (const int flags : {0, int(sr::kDrawOpaqueOnly), int(sr::kDrawTranslucentOnly)}) record("model " + std::to_string(flags) + how, [&] { draws.model(flags); });
                record("static prop" + how, [&] { draws.staticProp(0); });
                record("array" + how, [&] { draws.array(3); });
            }
            record("depth texture turn " + std::to_string(turn), [&] { draws.model(sr::kDrawShadowDepthTexture); });
        }
        const float white[3] = {1, 1, 1};
        studio.SetColorModulation(white);
        studio.SetAlphaModulation(1.0f);

        draws.addDecal(*decals_[0]);
        draws.addDecal(*decals_[1]);
        draws.addDecal(*decals_[0]);
        draws.setDecals(decals);
        record("decals", [&] { draws.model(0); });
        record("decals, opaque", [&] { draws.model(sr::kDrawOpaqueOnly); });
        record("decals, translucent", [&] { draws.model(sr::kDrawTranslucentOnly); });
        record("static prop decals", draws.propDecals);

        alignas(16) char flashlight[0x200] = {};
        auto* state = new (flashlight) FlashlightState_t();
        state->m_pSpotlightTexture = reinterpret_cast<ITexture*>(system_.FindTexture("effects/flashlight001", "Other textures", true, 0));
        state->m_fLinearAtten = 100.0f;
        state->m_FarZ = 1000.0f;
        for (float& c : state->m_Color) c = 1.0f;
        sr::Matrix4x4 projection = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
        auto* light = reinterpret_cast<sr::FlashlightState*>(flashlight);
        studio.AddShadow(asStudio(shadows_[0]), reinterpret_cast<void*>(71), light, &projection, nullptr);
        studio.AddShadow(nullptr, reinterpret_cast<void*>(72), light, &projection, nullptr);
        studio.AddShadow(asStudio(shadows_[1]), reinterpret_cast<void*>(73), light, &projection, nullptr);
        record("shadows", [&] { draws.model(0); });
        record("shadows, opaque", [&] { draws.model(sr::kDrawOpaqueOnly); });
        record("shadows, none wanted", [&] { draws.model(sr::kDrawNoShadows); });
        record("static prop shadows", draws.propShadows);
        draws.renderMesh(made_[0]);
        for (const int flags : {0, int(sr::kDrawOpaqueOnly), int(sr::kDrawTranslucentOnly), int(sr::kDrawNoShadows), int(sr::kDrawShadowDepthTexture)}) {
            record("mesh, shadows " + std::to_string(flags), [&] { draws.model(flags); });
            record("static prop with a mesh, shadows " + std::to_string(flags), [&] { draws.staticProp(flags); });
        }
        draws.renderMesh(nullptr);
        studio.ClearAllShadows();
        draws.setDecals(nullptr);
        studio.ResetMaterialOverridesByIndex();
        litPictures(studio, decals, draws);
        lightmaps(studio, draws);
        shadowedMaterials(studio, materials, draws);
        draws.picture();

        for (const sr::OverrideType type : {sr::OverrideType::Normal, sr::OverrideType::BuildShadows}) {
            studio.ForcedMaterialOverrideByIndex(0, asStudio(made_[2]), false);
            studio.ForcedMaterialOverride(asStudio(made_[0]), type);
            record("forced " + std::to_string(static_cast<int>(type)), [&] { draws.model(0); });
            studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
            studio.ResetMaterialOverridesByIndex();
        }

        // What the draw leaves in an eye's material, for a model that has eyes.
        draws.lookAt({40.0f, 30.0f, 70.0f});
        for (const bool translucent : {false, true}) {
            g64ms::IMaterial& eyes = *eyes_[translucent];
            for (const auto& [name, count] : kEyeVars) eyes.FindVar(name, nullptr, true)->SetVecValue(kUnset, count);
            eyes.FindVar("$glint", nullptr, true)->SetUndefined();
            studio.ForcedMaterialOverride(asStudio(&eyes), sr::OverrideType::Normal);
            line(std::string("- eyes") + (translucent ? ", translucent" : ""));
            draws.model(0);
            studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
            for (const auto& [name, count] : kEyeVars) {
                const float* v = eyes.FindVar(name, nullptr, true)->GetVecValueInternal();
                char text[160];
                std::snprintf(text, sizeof text, "%s %.4f %.4f %.4f %.4f", name, v[0], v[1], v[2], count > 3 ? v[3] : 0.0f);
                line(text);
                written_ += v[0] != kUnset[0];
            }
            g64ms::IMaterialVar& glint = *eyes.FindVar("$glint", nullptr, true);
            line(std::string("$glint ") + (glint.IsDefined() ? reinterpret_cast<g64tex::gmod::ITexture*>(glint.GetTextureValue())->GetName() : "none"));
        }

        // The proxy's $alpha and $color are drawn, not the draw's: as a material without proxies that is drawn with it.
        constexpr float half[3] = {0.5f, 1.0f, 0.5f}, grey[3] = {0.25f, 0.25f, 0.25f};
        const auto seen = [&](g64ms::IMaterial* material, float alpha, const float (&color)[3]) {
            studio.SetColorModulation(color);
            studio.SetAlphaModulation(alpha);
            studio.ForcedMaterialOverride(asStudio(material), sr::OverrideType::Normal);
            draws.picture();
            draws.model(0);
            studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
            return draws.picture();
        };
        const auto apart = [](const std::array<int, 3>& a, const std::array<int, 3>& b) { return (std::max)({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])}); };
        const auto compare = [&](const std::array<int, 3>& got, const std::array<int, 3>& expected, const std::array<int, 3>& drawsOwn) {
            pictures_ += apart(expected, drawsOwn) > 2 * kPictureTolerance;
            wrongPictures_ += apart(got, expected) > kPictureTolerance;
        };
        compare(seen(made_[1], 0.875f, half), seen(unlit_, 0.5f, half), seen(unlit_, 0.875f, half));
        compare(seen(coloured_, 1.0f, half), seen(unlit_, 1.0f, grey), seen(unlit_, 1.0f, half));
        studio.SetColorModulation(white);
        studio.SetAlphaModulation(1.0f);

        // A decal follows the flexes of the face it is on.
        if (!draws.faceDecal(*decals_[0])) return;
        draws.setDecals(decals);
        constexpr float black[3] = {0.0f, 0.0f, 0.0f};
        studio.SetColorModulation(black);
        studio.ForcedMaterialOverride(asStudio(unlit_), sr::OverrideType::Normal);
        for (const int flags : {0, int(sr::kDrawNoFlexes)}) {
            draws.decalPlace();
            draws.model(flags);
            const std::array<int, 3> face = draws.decalPlace();
            char text[80];
            std::snprintf(text, sizeof text, "%d %d %d", face[0], face[1], face[2]);
            shots_.push_back({model_ + ", face with a decal" + (flags ? ", no flexes" : ""), flags || draws.facesFlex ? text : kNoFlexes});
        }
        studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        studio.SetColorModulation(white);
        draws.setDecals(nullptr);
    }

    // What a flashlight adds to a model, its decals and a mesh in its place: the middle of the target.
    void litPictures(sr::IStudioRenderGMod& studio, sr::DecalHandle decals, const Draws& draws) {
        alignas(16) char flashlight[0x200] = {};
        auto* state = new (flashlight) FlashlightState_t();
        state->m_pSpotlightTexture = reinterpret_cast<ITexture*>(system_.FindTexture("vgui/white", "Other textures", true, 0));
        state->m_vecLightOrigin.Init(-100000.0f, 0.0f, 0.0f);
        state->m_fConstantAtten = 1.0f;
        state->m_FarZ = 1000000.0f;
        for (float& c : state->m_Color) c = 0.15f;
        // Every point lies in the middle of the light.
        sr::Matrix4x4 projection = {{{0, 0, 0, 0.5f}, {0, 0, 0, 0.5f}, {0, 0, 0, 0.5f}, {0, 0, 0, 1}}};
        const auto shot = [&](const std::string& name, const std::function<void(int)>& draw) {
            std::array<std::array<int, 3>, 2> seen{};
            for (const bool lit : {false, true}) {
                if (lit) studio.AddShadow(nullptr, nullptr, reinterpret_cast<sr::FlashlightState*>(flashlight), &projection, nullptr);
                draws.picture();
                draw(0);
                seen[lit] = draws.picture();
                studio.ClearAllShadows();
                char text[80];
                std::snprintf(text, sizeof text, "%d %d %d", seen[lit][0], seen[lit][1], seen[lit][2]);
                shots_.push_back({model_ + ", " + name + (lit ? ", lit" : ""), text});
            }
            brightened_ += seen[1] != seen[0];
        };
        const float grey[3] = {0.4f, 0.4f, 0.4f};
        studio.SetColorModulation(grey);
        studio.ForcedMaterialOverride(asStudio(made_[2]), sr::OverrideType::Normal);
        shot("model", draws.model);
        draws.setDecals(decals);
        shot("model with decals", draws.model);
        shot("static prop with decals", draws.staticProp);
        studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        draws.renderMesh(made_[2]);
        shot("mesh", draws.model);
        shot("static prop with a mesh and decals", draws.staticProp);
        draws.renderMesh(nullptr);
        draws.setDecals(nullptr);
        const float white[3] = {1, 1, 1};
        studio.SetColorModulation(white);
    }

    // What a draw leaves in $lightmap, whatever was in it before.
    void lightmaps(sr::IStudioRenderGMod& studio, const Draws& draws) {
        g64ms::IMaterial& material = *made_[2];
        g64ms::IMaterialVar& var = *material.FindVar("$lightmap", nullptr, true);
        g64ms::ITexture* white = system_.FindTexture("vgui/white", "Other textures", true, 0);
        g64ms::ITexture* light = system_.FindTexture("effects/flashlight001", "Other textures", true, 0);
        if (!procedural_) procedural_ = system_.CreateProceduralTexture("g64proxy_lightmap", "Lightmaps", 8, 8, IMAGE_FORMAT_BGRA8888, 0);
        const std::pair<const char*, std::function<void()>> befores[] = {
            {"nothing", [&] { var.SetUndefined(); }},
            {"a number", [&] { var.SetFloatValue(3.0f); }},
            {"a texture", [&] { var.SetTextureValue(white); }},
            {"a procedural texture", [&] { var.SetTextureValue(procedural_); }},
            {"a missing texture", [&] { var.SetTextureValue(system_.FindTexture("g64/no_such_texture", "Other textures", false, 0)); }},
            {"a name", [&] { var.SetStringValue("vgui/white"); }},
            {"a missing name", [&] { var.SetStringValue("g64/no_such_texture"); }},
        };
        studio.ForcedMaterialOverride(asStudio(&material), sr::OverrideType::Normal);
        for (const auto& [name, set] : befores) {
            line(std::string("- lightmap, ") + name + " before");
            const auto draw = [&](const char* how, g64ms::ITexture* lightmap, const std::function<void(int)>& with, int flags) {
                draws.setLightmap(lightmap);
                with(flags);
                line(std::string(how) + ": " + textureIn(var));
            };
            set();
            draw("model", nullptr, draws.model, 0);
            draw("model again", nullptr, draws.model, 0);
            set();
            draw("model, not its pass", nullptr, draws.model, sr::kDrawTranslucentOnly);
            set();
            draw("prop", nullptr, draws.staticProp, 0);
            draw("prop with one", light, draws.staticProp, 0);
            draw("prop without", nullptr, draws.staticProp, 0);
            draw("prop with a procedural one", procedural_, draws.staticProp, 0);
            draw("prop without that", nullptr, draws.staticProp, 0);
        }
        draws.setLightmap(nullptr);
        var.SetUndefined();
        studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
    }

    // A shadow is cut by the material it stands in front of, if that has holes or is blended.
    void shadowedMaterials(sr::IStudioRenderGMod& studio, int materials, const Draws& draws) {
        g64ms::IMaterialVar& var = *shadowBuild_->FindVar("$translucent_material", nullptr, true);
        for (g64ms::IMaterial* behind : {made_[2], holes_[0], made_[2], made_[4], holes_[1], made_[1], made_[3], holes_[0], static_cast<g64ms::IMaterial*>(nullptr)}) {
            for (int i = 0; behind && i < materials && i < 32; ++i) studio.ForcedMaterialOverrideByIndex(i, asStudio(behind), false);
            studio.ForcedMaterialOverride(asStudio(shadowBuild_), sr::OverrideType::BuildShadows);
            const std::string name = std::string("shadow of ") + (behind ? behind->GetName() : "its own");
            line("- " + name);
            draws.coverage();
            draws.model(0);
            const g64ms::IMaterial* held = var.type() == g64ms::MATERIAL_VAR_TYPE_MATERIAL ? var.GetMaterialValue() : nullptr;
            line("type " + std::to_string(var.type()) + ", " + (held ? held->GetName() : "none"));
            const std::string alpha = std::to_string(draws.coverage());
            shots_.push_back({model_ + ", " + name, alpha + " " + alpha + " " + alpha});
            studio.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
            studio.ResetMaterialOverridesByIndex();
        }
    }
    struct Shot {
        std::string name, colour;
    };
    size_t shots() const { return shots_.size(); }
    size_t brightened() const { return brightened_; }
    bool writeShots(const std::string& path) const {
        std::ofstream file(path, std::ios::binary);
        for (const Shot& shot : shots_) file << shot.name << "|" << shot.colour << "\n";
        return static_cast<bool>(file.flush());
    }
    // The pictures that differ from the file's by more than the tolerance.
    size_t compareShots(const std::string& path) const {
        std::ifstream file(path, std::ios::binary);
        size_t differing = 0, i = 0;
        for (std::string text; std::getline(file, text); ++i) {
            const size_t bar = text.find('|');
            if (text.substr(bar + 1) == kNoFlexes) continue;
            std::array<int, 3> theirs{}, ours{};
            const bool read = std::sscanf(text.c_str() + bar + 1, "%d %d %d", &theirs[0], &theirs[1], &theirs[2]) == 3;
            const bool there = read && i < shots_.size() && shots_[i].name == text.substr(0, bar);
            if (there) std::sscanf(shots_[i].colour.c_str(), "%d %d %d", &ours[0], &ours[1], &ours[2]);
            int apart = there ? 0 : 255;
            for (int c = 0; c < 3; ++c) apart = (std::max)(apart, std::abs(theirs[c] - ours[c]));
            if (apart <= kPictureTolerance) continue;
            if (differing++ < kShown) std::printf("    differs: %s, ours %d %d %d\n", text.c_str(), ours[0], ours[1], ours[2]);
        }
        return differing + (i != shots_.size());
    }

    size_t models() const { return models_; }
    size_t calls() const { return calls_; }
    size_t eyeVars() const { return written_; }
    // The pictures where the draw's $alpha would have shown, and those that show it.
    size_t pictures() const { return pictures_; }
    size_t wrongPictures() const { return wrongPictures_; }

    bool write(const std::string& path) const {
        std::ofstream file(path, std::ios::binary);
        for (const std::string& text : lines_) file << text << "\n";
        return static_cast<bool>(file.flush());
    }

    // The cases that differ from the file's; prints the first ones.
    size_t compare(const std::string& path) const {
        std::vector<std::string> stock;
        std::ifstream file(path, std::ios::binary);
        for (std::string text; std::getline(file, text);) stock.push_back(text);
        const auto theirs = cases(stock), ours = cases(lines_);
        size_t differing = theirs.size() != ours.size();
        for (size_t i = 0; i < (std::min)(theirs.size(), ours.size()); ++i) {
            if (theirs[i] == ours[i]) continue;
            if (differing++ >= kShown) continue;
            std::printf("    differs: %s\n", theirs[i].front().c_str());
            for (size_t l = 1; l < (std::max)(theirs[i].size(), ours[i].size()) && l < 14; ++l)
                std::printf("      %-70s | %s\n", l < theirs[i].size() ? theirs[i][l].c_str() : "", l < ours[i].size() ? ours[i][l].c_str() : "");
        }
        return differing;
    }

private:
    static constexpr char kNoFlexes[] = "made without flexes";
    static constexpr char kHoles[] = "vgui/gradient-l";
    static constexpr size_t kShown = 12;
    static constexpr int kPictureTolerance = 6;
    static constexpr float kUnset[4] = {-77, -77, -77, -77};
    static constexpr std::pair<const char*, int> kEyeVars[] = {{"$eyeorigin", 3}, {"$eyeup", 3}, {"$irisu", 4}, {"$irisv", 4}, {"$glintu", 4}, {"$glintv", 4}};
    using Case = std::vector<std::string>;

    static sr::Material* asStudio(g64ms::IMaterial* material) { return reinterpret_cast<sr::Material*>(material); }
    static std::vector<Case> cases(const std::vector<std::string>& lines) {
        std::vector<Case> list;
        std::string model;
        for (const std::string& text : lines) {
            if (text.starts_with('=')) model = text;
            else if (text.starts_with("- ")) list.push_back({model + text});
            else if (!list.empty()) list.back().push_back(text);
        }
        return list;
    }

    g64ms::IMaterial* create(const char* name, const char* shader, std::initializer_list<std::pair<const char*, const char*>> keys, std::initializer_list<std::pair<const char*, float>> proxies) {
        auto* tree = new ::KeyValues(shader);
        tree->SetString("$basetexture", "vgui/white");
        for (const auto& [key, value] : keys) tree->SetString(key, value);
        if (proxies.size()) {
            ::KeyValues* block = tree->FindKey("Proxies", true);
            for (const auto& [proxy, value] : proxies) block->FindKey(proxy, true)->SetFloat("value", value);
        }
        g64ms::IMaterial* material = system_.CreateMaterial(name, reinterpret_cast<g64ms::KeyValues*>(tree));
        material->IncrementReferenceCount();
        material->Refresh();
        return material;
    }
    void make() {
        made_ = {create("g64proxy_opaque", "VertexLitGeneric", {{"$model", "1"}}, {{"G64First", 0.0f}, {"G64Second", 0.0f}}),
                 create("g64proxy_fades", "UnlitGeneric", {{"$model", "1"}}, {{"G64Alpha", 0.5f}}),
                 create("g64proxy_plain", "VertexLitGeneric", {{"$model", "1"}}, {}),
                 create("g64proxy_glass", "UnlitGeneric", {{"$model", "1"}, {"$translucent", "1"}}, {{"G64Alpha", 0.25f}, {"G64Last", 0.0f}}),
                 create("g64proxy_plainglass", "VertexLitGeneric", {{"$model", "1"}, {"$translucent", "1"}}, {})};
        const auto eyes = [&](const char* name, const char* translucent) {
            return create(name, "UnlitGeneric", {{"$model", "1"}, {"$translucent", translucent}, {"$eyeorigin", "[0 0 0]"}, {"$eyeup", "[0 0 0]"}, {"$irisu", "[0 0 0 0]"}, {"$irisv", "[0 0 0 0]"},
                                                 {"$glintu", "[0 0 0 0]"}, {"$glintv", "[0 0 0 0]"}, {"$glint", "0"}}, {});
        };
        coloured_ = create("g64proxy_colored", "UnlitGeneric", {{"$model", "1"}}, {{"G64Color", 0.25f}});
        eyes_ = {eyes("g64proxy_eyes0", "0"), eyes("g64proxy_eyes1", "1")};
        shadowBuild_ = create("g64proxy_shadowbuild", "ShadowBuild", {{"$model", "1"}}, {});
        holes_ = {create("g64proxy_holes0", "VertexLitGeneric", {{"$model", "1"}, {"$alphatest", "1"}, {"$basetexture", kHoles}}, {}),
                  create("g64proxy_holes1", "VertexLitGeneric", {{"$model", "1"}, {"$alphatest", "1"}, {"$basetexture", kHoles}, {"$basetexturetransform", "center .5 .5 scale 1 1 rotate 180 translate 0 0"}}, {})};
        unlit_ = create("g64proxy_unlit", "UnlitGeneric", {{"$model", "1"}}, {});
        decals_ = {create("g64proxy_decal0", "VertexLitGeneric", {{"$decal", "1"}, {"$translucent", "1"}}, {{"G64Decal", 0.0f}}),
                   create("g64proxy_decal1", "VertexLitGeneric", {{"$decal", "1"}, {"$translucent", "1"}}, {{"G64Decal", 0.0f}})};
        shadows_ = {create("g64proxy_shadow0", "UnlitGeneric", {{"$model", "1"}, {"$translucent", "1"}}, {{"G64Shadow", 0.0f}}),
                    create("g64proxy_shadow1", "UnlitGeneric", {{"$model", "1"}}, {{"G64Shadow", 0.0f}})};
    }
    static std::string textureIn(g64ms::IMaterialVar& var) {
        if (var.type() != g64ms::MATERIAL_VAR_TYPE_TEXTURE) return "type " + std::to_string(var.type());
        auto* texture = reinterpret_cast<g64tex::gmod::ITexture*>(var.GetTextureValue());
        return std::string(texture->GetName()) + (texture->IsError() ? ", an error" : "");
    }
    void line(std::string text) { lines_.push_back(std::move(text)); }
    void record(const std::string& name, const std::function<void()>& draw) {
        line("- " + name);
        proxies_.calls.clear();
        proxies_.recording = true;
        draw();
        proxies_.recording = false;
        calls_ += proxies_.calls.size();
        lines_.insert(lines_.end(), proxies_.calls.begin(), proxies_.calls.end());
        // What Lua reads afterwards.
        for (g64ms::IMaterial* material : made_) {
            float r, g, b;
            material->GetColorModulation(&r, &g, &b);
            char text[128];
            std::snprintf(text, sizeof text, "%s holds %.3f %.3f %.3f, %.3f", material->GetName(), r, g, b, material->GetAlphaModulation());
            line(text);
        }
    }

    g64ms::IMaterialSystem& system_;
    RecordedProxies& proxies_;
    std::vector<g64ms::IMaterial*> made_, decals_, shadows_;
    std::vector<std::string> lines_;
    std::string model_;
    std::vector<Shot> shots_;
    size_t brightened_ = 0;
    g64ms::IMaterial *unlit_ = nullptr, *coloured_ = nullptr, *shadowBuild_ = nullptr;
    std::array<g64ms::IMaterial*, 2> holes_{};   // alpha tested, one with its texture turned round
    std::array<g64ms::IMaterial*, 2> eyes_{};
    g64ms::ITexture* procedural_ = nullptr;
    size_t written_ = 0;
    size_t models_ = 0, calls_ = 0, pictures_ = 0, wrongPictures_ = 0;
};

}   // namespace parity
