// Part of moduletest: what a material and its variables answer, as Lua reads them (IMaterial's Get and Set functions,
// surface.GetTextureSize). Every expectation is stock's: the test runs over the game's material system too (system=game).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "KeyValues.h"
#include "gmod/imaterialsystem.h"
#include "../render/textures/gmod_interfaces.h"

namespace parity {

class MaterialValuesTest {
public:
    using Check = std::function<void(bool ok, const char* what, const std::string& detail)>;

    // `console` is the text the material system's warnings are added to.
    MaterialValuesTest(g64ms::IMaterialSystem& system, std::string& console, Check check) : system_(system), console_(console), check_(std::move(check)) {}

    void run() {
        material_ = &made("g64test/values", "brick/brickfloor001a");
        numbers();
        texts();
        warnings();
        sizes();
        keptMaterial();
        targets();
        namedTargets();
        onModel();
    }

private:
    using Texture = g64tex::gmod::ITexture;

    static g64ms::KeyValues* tree(const char* baseTexture) {
        auto* keys = new ::KeyValues("UnlitGeneric");
        keys->SetString("$basetexture", baseTexture);
        keys->SetString("$word", "word");
        keys->SetInt("$number", 7);
        return reinterpret_cast<g64ms::KeyValues*>(keys);
    }
    // As the client's CreateMaterial: made, refreshed, one reference.
    g64ms::IMaterial& made(const char* name, const char* baseTexture) {
        g64ms::IMaterial* material = system_.CreateMaterial(name, tree(baseTexture));
        material->Refresh();
        return *material;
    }
    g64ms::IMaterialVar& var(const char* name) { return *material_->FindVar(name, nullptr, true); }
    Texture* texture(const char* name) { return reinterpret_cast<Texture*>(system_.FindTexture(name, "Other textures", true, 0)); }
    static g64ms::ITexture* plain(Texture* texture) { return reinterpret_cast<g64ms::ITexture*>(texture); }
    void check(bool ok, const char* what, const std::string& detail = {}) { check_(ok, what, detail); }

    static bool holds(const g64ms::IMaterialVar& v, int whole, float x, float y, float z, float w) {
        const float* n = v.GetVecValueInternal();
        return v.GetIntValueInternal() == whole && n[0] == x && n[1] == y && n[2] == z && n[3] == w;
    }
    static std::string shown(const g64ms::IMaterialVar& v) {
        const float* n = v.GetVecValueInternal();
        char text[160];
        std::snprintf(text, sizeof text, "type %d, %d components, %d, %g %g %g %g", v.type(), v.VectorSizeInternal(), v.GetIntValueInternal(), n[0], n[1], n[2], n[3]);
        return text;
    }

    void numbers() {
        size_t wrong = 0;
        g64ms::IMaterialVar& v = var("$number");
        for (int i = 0; i < 256; ++i) {
            const float gamma = static_cast<float>(i) / 255.0f;
            const float expected = gamma >= 0.95f ? 1.0f : static_cast<float>(std::pow(static_cast<double>(static_cast<float>(i) * 0.003921569f), static_cast<double>(2.2f)));
            v.SetVecValue3(gamma, 0.0f, 0.0f);
            float linear[3];
            v.GetLinearVecValue(linear, 3);
            wrong += std::memcmp(&linear[0], &expected, sizeof expected) != 0;
        }
        check(wrong == 0, "a colour is linear by stock's table, bit for bit", std::to_string(wrong) + " of 256 differ");

        constexpr float nan = std::numeric_limits<float>::quiet_NaN();
        v.SetFloatValue(5.0f);
        v.SetFloatValue(nan);
        check(holds(v, 5, 5, 5, 5, 5), "a NaN is not stored over a float", shown(v));
        v.SetVecValue3(1, 2, 3);
        v.SetVecValue3(1, nan, 3);
        check(holds(v, 1, 1, 2, 3, 0), "nor over a vector", shown(v));

        v.SetVecValue2(1, 2);
        v.SetVecComponentValue(9, 0);
        check(holds(v, 1, 9, 2, 0, 0), "a component leaves the whole number", shown(v));
        v.SetVecComponentValue(8, 2);
        check(holds(v, 1, 9, 2, 8, 0) && v.VectorSizeInternal() == 2, "a component right behind the last does not lengthen the vector", shown(v));
        v.SetVecComponentValue(7, 3);
        check(holds(v, 1, 9, 2, 0, 7) && v.VectorSizeInternal() == 3, "one further on lengthens it up to there", shown(v));

        g64ms::VMatrix matrix{};
        for (int i = 0; i < 16; ++i) matrix.m[i / 4][i % 4] = static_cast<float>(i);
        v.SetMatrixValue(matrix);
        check(holds(v, 0, 0, 0, 0, 0), "a matrix clears the numbers", shown(v));
        check(!std::strcmp(v.GetStringValue(), "[ 0.000 4.000 8.000 12.000 1.000 5.000 9.000 13.000 2.000 6.000 10.000 14.000 3.000 7.000 11.000 15.000 ]"), "and is printed by columns", v.GetStringValue());
        v.SetFloatValue(5.0f);
        v.SetTextureValue(plain(texture("vgui/white")));
        check(holds(v, 0, 0, 0, 0, 0), "a texture clears the numbers", shown(v));
        v.SetFloatValue(5.0f);
        v.SetUndefined();
        check(holds(v, 5, 5, 5, 5, 5), "an undefined value keeps them", shown(v));
    }

    // ITexture:Download() of a render target makes it opaque black.
    void targets() {
        system_.BeginRenderTargetAllocation();
        g64ms::ITexture* target = system_.CreateNamedRenderTargetTextureEx("_rt_g64test_download", 64, 64, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_BGRA8888);
        system_.EndRenderTargetAllocation();
        system_.BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
        ctx->BeginRender();
        const auto pixel = [&] {
            std::vector<unsigned char> rgba(64 * 64 * 4, 7);
            ctx->PushRenderTargetAndViewport(target);
            ctx->ReadPixels(0, 0, 64, 64, rgba.data(), IMAGE_FORMAT_RGBA8888);
            ctx->PopRenderTargetAndViewport();
            char text[40];
            std::snprintf(text, sizeof text, "%d %d %d %d", rgba[0], rgba[1], rgba[2], rgba[3]);
            return std::string(text);
        };
        const std::string made = pixel();
        ctx->PushRenderTargetAndViewport(target);
        ctx->ClearColor4ub(10, 20, 30, 40);
        ctx->ClearBuffers(true, false, false);
        ctx->PopRenderTargetAndViewport();
        const std::string cleared = pixel();
        reinterpret_cast<Texture*>(target)->Download(nullptr, 0);
        const std::string downloaded = pixel();
        ctx->EndRender();
        system_.EndFrame();
        // The game's own renderer gives no pixels back in this window.
        if (made == "7 7 7 7" && cleared == made) return static_cast<void>(std::printf("  not checked: a render target after Download, no pixels can be read\n"));
        check(made == "0 0 0 255" && cleared == "10 20 30 40" && downloaded == "0 0 0 255", "a render target is opaque black when made and after Download", made + ", " + cleared + ", " + downloaded);
    }

    // A second render target of a name is the first one made anew (GetRenderTargetEx, for a name the client does not know itself).
    void namedTargets() {
        const auto make = [&](const char* name, int width, int height, ImageFormat format, MaterialRenderTargetDepth_t depth, unsigned flags) {
            return reinterpret_cast<Texture*>(system_.CreateNamedRenderTargetTextureEx(name, width, height, RT_SIZE_NO_CHANGE, format, depth, flags, 0));
        };
        const auto described = [](const Texture* texture) {
            if (!texture) return std::string("none");
            char text[160];
            std::snprintf(text, sizeof text, "%dx%d, format %d, flags %x%s%s", texture->GetActualWidth(), texture->GetActualHeight(), static_cast<int>(texture->GetImageFormat()),
                          texture->GetFlags(), texture->IsRenderTarget() ? "" : ", no target", texture->IsError() ? ", error" : "");
            return std::string(text);
        };
        const auto is = [&](const Texture* texture, const Texture* expected, const char* description, const char* what) {
            check(texture == expected && described(texture) == description, what, described(texture) + (texture == expected ? "" : ", another texture"));
        };
        constexpr const char* kName = "_rt_g64test_twice";
        Texture* first = make(kName, 64, 32, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 4);
        is(first, first, "64x32, format 12, flags a104", "a render target");
        const auto colour = [&](Texture* target, bool fill) {
            system_.BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
            ctx->BeginRender();
            std::vector<unsigned char> rgba(32 * 32 * 4, 7);
            ctx->PushRenderTargetAndViewport(plain(target));
            if (fill) {
                ctx->ClearColor4ub(10, 20, 30, 40);
                ctx->ClearBuffers(true, false, false);
            }
            ctx->ReadPixels(0, 0, 32, 32, rgba.data(), IMAGE_FORMAT_RGBA8888);
            ctx->PopRenderTargetAndViewport();
            ctx->EndRender();
            system_.EndFrame();
            char text[40];
            std::snprintf(text, sizeof text, "%d %d %d %d", rgba[0], rgba[1], rgba[2], rgba[3]);
            return std::string(text);
        };
        const bool pixels = colour(first, true) == "10 20 30 40";
        if (!pixels) std::printf("  not checked: the contents of a render target made twice, no pixels can be read\n");
        const auto emptied = [&](const char* what) {
            if (!pixels) return;
            const std::string seen = colour(first, false);
            check(seen == "0 0 0 255", what, seen);
            colour(first, true);
        };
        is(make("_RT_G64TEST_TWICE", 64, 32, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 4), first, "64x32, format 12, flags a104", "the same target again");
        emptied("and it is empty");
        is(make(kName, 128, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 4), first, "128x64, format 12, flags a104", "of another size");
        emptied("and it is empty");
        is(make(kName, 128, 64, IMAGE_FORMAT_RGBA16161616F, MATERIAL_RT_DEPTH_SHARED, 4), first, "128x64, format 24, flags a104", "of another format");
        is(make(kName, 128, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 8), first, "128x64, format 12, flags a10c", "with another flag: the old one stays");
        emptied("and it is empty");
        is(make(kName, 128, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SEPARATE, 0), first, "128x64, format 12, flags 1a10c", "with a depth buffer of its own");
        emptied("and it is empty");
        is(make(kName, 64, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_NONE, 0), first, "64x64, format 12, flags 80a10c", "without one again");
        emptied("and it is empty");
        is(texture(kName), first, "64x64, format 12, flags 80a10c", "FindTexture gives it too");

        // Every call that made it held it once; FindTexture hands out no reference (0x1BE00).
        for (int held = 7; held > 1; --held) first->DecrementReferenceCount();
        first->DeleteIfUnreferenced();
        const bool kept = system_.IsTextureLoaded(kName);
        first->DecrementReferenceCount();
        check(kept, "each call holds the target once");

        console_.clear();
        Texture* white = texture("vgui/white");
        const std::string before = described(white);
        const std::string warning = "Tried to create a render target, but a non RT texture with same name (VGUI/white) already exists!\n";
        check(!make("VGUI/white", 64, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 0) && described(white) == before && console_.find(warning) != std::string::npos,
              "no render target of the name of a file texture, with a warning", console_);
        console_.clear();
        check(!make("error", 64, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 0) && !console_.empty(), "nor of the error texture's", console_);
        console_.clear();
        Texture* bits = reinterpret_cast<Texture*>(system_.CreateProceduralTexture("g64test_bits", "Other textures", 8, 8, IMAGE_FORMAT_BGRA8888, 0));
        check(bits && !make("g64test_bits", 64, 64, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 0) && !console_.empty(), "nor of a procedural texture's", console_);

        Texture* missing = texture("g64test/not_there");
        check(missing->IsError(), "a texture without a file is an error");
        is(make("g64test/not_there", 64, 32, IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_SHARED, 0), missing, "64x32, format 12, flags a100", "it becomes the render target of its name");
    }

    // A material read for a model is read without $ignorez, and what a change of the shader configuration makes of it.
    void onModel() {
        g64ms::IMaterial* material = system_.FindMaterialEx("vgui/notices/undo", "Model textures", 1, true, nullptr);
        material->IncrementReferenceCount();
        const auto ignoresZ = [&] { return material->GetMaterialVarFlag(MATERIAL_VAR_IGNOREZ); };
        const bool read = ignoresZ();
        const MaterialSystem_Config_t before = system_.GetCurrentConfigForVideoCard();
        const auto change = [&](const MaterialSystem_Config_t& config) {
            system_.OverrideConfig(config, false);
            for (int i = 0; i < 100; ++i) {   // ours takes the change over several frames
                system_.BeginFrame(0.015f);
                system_.EndFrame();
                system_.SwapBuffers();
            }
        };
        MaterialSystem_Config_t config = before;
        config.nFullbright = 1;
        change(config);
        const bool changed = ignoresZ();
        change(before);
        const bool back = ignoresZ();
        check_(!read && !changed && !back, "a model's material has no $ignorez, after a change of the shader configuration neither",
               std::to_string(read) + ", " + std::to_string(changed) + ", " + std::to_string(back));
        material->DecrementReferenceCount();
    }

    void texts() {
        g64ms::IMaterialVar& v = var("$word");
        Texture* white = texture("vgui/white");
        v.SetTextureValue(plain(white));
        check(!std::strcmp(v.GetStringValue(), white->GetName()), "the text of a texture is its name", v.GetStringValue());
        console_.clear();
        v.SetTextureValue(nullptr);
        check(v.GetTextureValue() == plain(texture("error")) && console_.find("CMaterialVar::SetTextureValue is being set to NULL, falling back to error texture!\n") != std::string::npos,
              "no texture is the error texture, with a warning", console_);
        v.SetStringValue("word");
    }

    void warnings() {
        console_.clear();
        const g64ms::IMaterialVar& absent = *material_->FindVar("$absent", nullptr, true);
        check(console_ == std::string("No such variable \"$absent\" for material \"") + material_->GetName() + "\"\n" && std::strcmp(absent.GetName(), "$dummyvar") == 0,
              "a variable that is not there", std::string(absent.GetName()) + ", " + console_);
        const auto named = [&](const char* asked, const char* expected) {
            const std::string got = texture(asked)->GetName();
            check(got == expected, "the name of a texture", got);
        };
        named("VGUI\\white.vmt", "vgui/white");
        named("g64test/no.such.texture", "g64test/no.such");
        named("g64test/none.hdr", "g64test/none.hdr");
        check(!texture("error")->IsError() && texture("g64test/none")->IsError(), "the error texture itself is no error");
        g64ms::IMaterialVar& v = var("$word");
        const auto linear = [&](const char* expected, const char* what) {
            console_.clear();
            float values[3] = {11, 12, 13};
            v.GetLinearVecValue(values, 3);
            check(console_ == expected && values[0] == 11 && values[1] == 12 && values[2] == 13, what, console_);
        };
        linear("CMaterialVar::GetVecValue: trying to get a vec value for $word which is of type 1\n", "a text has no linear value: one warning, the values untouched");
        v.SetTextureValue(plain(texture("vgui/white")));
        linear("CMaterialVar::GetVecValue: trying to get a vec value for $word which is of type 3\n", "nor has a texture");
        console_.clear();
        check(!v.GetMaterialValue() && console_ == std::string("Requesting material value from var \"$word\" which is not a material value (material: ") + material_->GetName() + ")\n",
              "a texture is no material, with a warning", console_);
        v.SetStringValue("word");
    }

    struct Answers {
        int width, height, frames;
        float reflectivity[3];
        bool operator==(const Answers& o) const { return width == o.width && height == o.height && frames == o.frames && std::memcmp(reflectivity, o.reflectivity, sizeof reflectivity) == 0; }
        std::string text() const {
            char out[160];
            std::snprintf(out, sizeof out, "%dx%d, %d frames, %.4f %.4f %.4f", width, height, frames, reflectivity[0], reflectivity[1], reflectivity[2]);
            return out;
        }
    };
    Answers answers() {
        Answers a{material_->GetMappingWidth(), material_->GetMappingHeight(), material_->GetNumAnimationFrames(), {}};
        g64ms::MaterialVec3 reflectivity;
        material_->GetReflectivity(reflectivity);
        a.reflectivity[0] = reflectivity.x;
        a.reflectivity[1] = reflectivity.y;
        a.reflectivity[2] = reflectivity.z;
        return a;
    }

    void sizes() {
        const Answers made = answers();
        Texture* other = texture("dev/water_normal");
        check(other->GetMappingWidth() != made.width && other->GetNumAnimationFrames() != made.frames, "the two test textures differ",
              made.text() + ", " + std::to_string(other->GetMappingWidth()) + ", " + std::to_string(other->GetNumAnimationFrames()));
        var("$basetexture").SetTextureValue(plain(other));
        check(answers() == made, "another texture changes nothing of the material's size, frames and reflectivity", answers().text());
        material_->RefreshPreservingMaterialVars();
        const Answers kept = answers();
        check(kept.width == other->GetMappingWidth() && kept.height == other->GetMappingHeight() && kept.frames == other->GetNumAnimationFrames(), "until the material is precached again", kept.text());
        var("$basetexture").SetUndefined();
        material_->RefreshPreservingMaterialVars();
        const Answers none = answers();
        check(none.width == texture("error")->GetMappingWidth() && std::memcmp(none.reflectivity, kept.reflectivity, sizeof none.reflectivity) == 0,
              "without a texture the error texture gives the size and the reflectivity stays", none.text());
        material_->Refresh();
        check(answers() == made, "a refresh reads the parameters again", answers().text());
        material_->SetMaterialVarFlag(1u << 13, true);
        check((var("$flags").GetIntValueInternal() & (1 << 13)) && (var("$flags_defined").GetIntValueInternal() & (1 << 13)), "a flag that changes counts as defined");
    }

    // CreateMaterial of a name whose material is still there from before (client.dll 0x12EB56).
    void keptMaterial() {
        var("$number").SetIntValue(99);
        g64ms::KeyValues* keys = tree("vgui/white");
        reinterpret_cast<::KeyValues*>(keys)->SetInt("$number", 8);
        reinterpret_cast<::KeyValues*>(keys)->SetInt("$fresh", 1);
        material_->SetShaderAndParams(keys);
        reinterpret_cast<::KeyValues*>(keys)->deleteThis();
        bool fresh = false;
        material_->FindVar("$fresh", &fresh, false);
        check(var("$number").GetIntValueInternal() == 8 && fresh && !std::strcmp(var("$basetexture").GetStringValue(), "vgui/white") &&
                  answers().width == texture("vgui/white")->GetMappingWidth(),
              "a material given new parameters has them, and no old ones", shown(var("$number")) + ", " + answers().text());
    }

    g64ms::IMaterialSystem& system_;
    std::string& console_;
    Check check_;
    g64ms::IMaterial* material_ = nullptr;
};

}   // namespace parity
