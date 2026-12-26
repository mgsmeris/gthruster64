// Decals on models with more bones than the shaders have places for (moduletest, decals=1): what they change in the picture has to lie
// on the model, with every bone somewhere else, and under a flashlight too.
#pragma once
#include "../sr/bone_pose.h"
#include "../sr/corpus.h"
#include "../sr/gmod/istudiorender_gmod.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace parity {

class DecalBonesTest {
public:
    using Picture = std::vector<unsigned char>;
    using Check = std::function<void(bool, const std::string&, const std::string&)>;
    struct Screen {
        int width = 0, height = 0;
        std::function<void(const sr::Vec3& eye)> look;    // clears the target and looks along +x from there
        std::function<Picture()> read;                    // RGBA
        std::function<void()> nextFrame;
    };

    DecalBonesTest(g64ms::IMaterialSystem& system, sr::IStudioRenderGMod& studio, Screen screen, Check check)
        : system_(system), studio_(studio), screen_(std::move(screen)), check_(std::move(check)) {
        plain_ = system_.FindMaterial("models/debug/debugwhite", "Model textures", true, nullptr);
        plain_->IncrementReferenceCount();
    }

    void run(const std::string& name, sr::ModelFiles& files, sr::StudioHardwareData& hardware) {
        const auto& header = *reinterpret_cast<const sr::MdlHeader*>(files.mdl.data());
        const float size = header.hullMax.z - header.hullMin.z;
        const sr::Vec3 middle = {(header.hullMin.x + header.hullMax.x) / 2, (header.hullMin.y + header.hullMax.y) / 2, (header.hullMin.z + header.hullMax.z) / 2};
        // Standing as the file has it, away from where matrices left by other draws would put it, and no two neighbours quite alike.
        sr::MdlView view;
        std::string error;
        if (!view.open(files.mdl.data(), files.mdl.size(), &error)) return check_(false, "the model opens", name + ": " + error);
        const std::vector<sr::BonePose> poses = sr::readBonePoses(view);
        std::vector<sr::Matrix3x4> bones(poses.size());
        for (size_t i = 0; i < bones.size(); ++i) {
            const sr::BoneMatrix place = {{{1, 0, 0, 300.0f}, {0, 1, 0, 200.0f + 0.5f * static_cast<float>(i % 3)}, {0, 0, 1, 100.0f + 0.5f * static_cast<float>(i % 2)}}};
            const sr::BoneMatrix boneToWorld = sr::concatTransforms(place, inverse(poses[i].poseToBone));
            std::memcpy(&bones[i], &boneToWorld, sizeof boneToWorld);
        }
        const sr::Vec3 eye = {300.0f + middle.x - size * 1.3f, 200.0f + middle.y, 100.0f + middle.z};
        // The engine holds the materials of its models and decals; stock's material system shows the error texture for one nobody holds.
        std::array<sr::Material*, 32> list = {};
        const int listed = studio_.GetMaterialList(files.mdl.data(), static_cast<int>(list.size()), list.data());
        for (int i = 0; i < listed; ++i) reinterpret_cast<g64ms::IMaterial*>(list[static_cast<size_t>(i)])->IncrementReferenceCount();
        for (const char* decal : {"decals/blood1", "decals/blood1_subrect"}) system_.FindMaterial(decal, "Decal textures", true, nullptr)->IncrementReferenceCount();
        const sr::DecalHandle decals = studio_.CreateDecalList(&hardware);
        auto* blood = reinterpret_cast<sr::Material*>(system_.FindMaterial("decals/blood1_subrect", "Decal textures", true, nullptr));
        for (const float up : {-0.3f, 0.0f, 0.3f}) {
            float ray[24] = {};   // Ray_t: the start, the way, no box
            ray[0] = eye.x; ray[1] = eye.y; ray[2] = eye.z + size * up;
            ray[4] = size * 3;
            studio_.AddDecal(decals, files.mdl.data(), bones.data(), ray, {0, 0, 1}, blood, size / 4, 0, false, sr::kAddDecalToAllLods, 0.0f, 0.0f);
        }
        sr::DrawModelInfo info = {};
        info.studioHdr = files.mdl.data();
        info.hardwareData = &hardware;
        for (sr::Vec3& side : info.ambientCube) side = {0.6f, 0.6f, 0.6f};
        bool flexed = false;   // every third in full
        const auto picture = [&](sr::DecalHandle shown) {
            info.decals = shown;
            screen_.look(eye);
            sr::DrawModelResults results = {};
            float *flexes = nullptr, *delayed = nullptr;
            if (flexed) {
                studio_.LockFlexWeights(header.numFlexDesc, &flexes, &delayed);
                for (int f = 0; f < header.numFlexDesc; ++f) flexes[f] = delayed[f] = f % 3 == 0 ? 1.0f : 0.0f;
                studio_.UnlockFlexWeights();
            }
            studio_.DrawModel(&results, info, bones.data(), flexes, delayed, {0, 0, 0}, flexed ? 0 : sr::kDrawNoFlexes);
            return screen_.read();
        };
        // The first flexed draw of the model, with a material that is loaded already.
        if (header.numFlexDesc > 0) {
            studio_.ForcedMaterialOverride(reinterpret_cast<sr::Material*>(plain_), sr::OverrideType::Normal);
            for (; warmUps_ > 0; --warmUps_) picture(nullptr), screen_.nextFrame();
            // Also in the next level of detail, whose morphs are made at that draw.
            for (int lod = hardware.rootLod; lod < (std::min)(hardware.rootLod + 2, hardware.numLods); ++lod) {
                info.lod = lod;
                flexed = true;
                const Picture first = picture(nullptr);
                screen_.nextFrame();
                const Picture later = picture(nullptr);
                flexed = false;
                const Picture still = picture(nullptr);
                const size_t apart = differing(first, later), moved = differing(later, still);
                check_(apart == 0 && moved > 0, "the first flexed draw of a model has its flexes",
                       name + ", level " + std::to_string(lod) + ": " + std::to_string(apart) + " pixels differ from the next, the flexes change " + std::to_string(moved));
            }
            info.lod = 0;
            studio_.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        }
        flexed = header.numFlexDesc > 0;
        picture(decals);   // the first use loads the materials: our material system has their textures a frame later
        screen_.nextFrame();
        screen_.look(eye);
        const Picture empty = screen_.read();

        alignas(16) char flashlight[0x200] = {};
        auto* state = new (flashlight) FlashlightState_t();
        state->m_pSpotlightTexture = reinterpret_cast<ITexture*>(system_.FindTexture("vgui/white", "Other textures", true, 0));
        state->m_vecLightOrigin.Init(-100000.0f, 0.0f, 0.0f);
        state->m_fConstantAtten = 1.0f;
        state->m_FarZ = 1000000.0f;
        for (float& c : state->m_Color) c = 0.3f;
        sr::Matrix4x4 projection = {{{0, 0, 0, 0.5f}, {0, 0, 0, 0.5f}, {0, 0, 0, 0.5f}, {0, 0, 0, 1}}};
        for (const auto& [lit, flexes] : {std::pair(false, false), std::pair(false, true), std::pair(true, true), std::pair(true, false)}) {
            flexed = flexes && header.numFlexDesc > 0;
            studio_.ClearAllShadows();
            if (lit) studio_.AddShadow(nullptr, nullptr, reinterpret_cast<sr::FlashlightState*>(flashlight), &projection, nullptr);
            const Picture plain = picture(nullptr), painted = picture(decals);
            size_t body = 0, on = 0, off = 0;
            for (int y = 0; y < screen_.height; ++y)
                for (int x = 0; x < screen_.width; ++x) {
                    body += differs(plain, empty, x, y);
                    if (differs(painted, plain, x, y)) ++(beside(plain, empty, x, y) ? on : off);
                }
            check_(body > 200 && on > body / 50 && off == 0, "decals of a model with many bones are on the model" + std::string(lit ? ", under a flashlight" : "") + (flexed ? ", with flexes" : ""),
                   name + ", " + std::to_string(header.numBones) + " bones: " + std::to_string(body) + " pixels of the model, decals on " + std::to_string(on) + ", beside it on " + std::to_string(off));
        }
        studio_.ClearAllShadows();
        studio_.DestroyDecalList(decals);
    }

private:
    // Of a turn and a move.
    static sr::BoneMatrix inverse(const sr::BoneMatrix& a) {
        sr::BoneMatrix out;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) out.m[r][c] = a.m[c][r];
            out.m[r][3] = -(a.m[0][r] * a.m[0][3] + a.m[1][r] * a.m[1][3] + a.m[2][r] * a.m[2][3]);
        }
        return out;
    }
    bool differs(const Picture& a, const Picture& b, int x, int y) const {
        const size_t at = (static_cast<size_t>(y) * static_cast<size_t>(screen_.width) + static_cast<size_t>(x)) * 4;
        for (size_t c = 0; c < 3; ++c)
            if (std::abs(a[at + c] - b[at + c]) > 4) return true;
        return false;
    }
    size_t differing(const Picture& a, const Picture& b) const {
        size_t count = 0;
        for (int y = 0; y < screen_.height; ++y)
            for (int x = 0; x < screen_.width; ++x) count += differs(a, b, x, y);
        return count;
    }
    // The model is there or one pixel away: a decal is drawn a little in front of it.
    bool beside(const Picture& plain, const Picture& empty, int x, int y) const {
        for (int v = (std::max)(y - 1, 0); v <= (std::min)(y + 1, screen_.height - 1); ++v)
            for (int u = (std::max)(x - 1, 0); u <= (std::min)(x + 1, screen_.width - 1); ++u)
                if (differs(plain, empty, u, v)) return true;
        return false;
    }

    g64ms::IMaterialSystem& system_;
    sr::IStudioRenderGMod& studio_;
    Screen screen_;
    Check check_;
    g64ms::IMaterial* plain_ = nullptr;
    int warmUps_ = 30;   // frames for the textures of plain_
};

}   // namespace parity
