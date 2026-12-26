// A flashlight's shadow map on a prop (moduletest, shadows=1): the shadow a second prop casts on it, and the lit side of the prop
// itself, which has to stay as clean as without a shadow map. Each case is one picture with the map and one without.
#pragma once
#include "decal_bones_test.h"

#include <chrono>
#include <cstdio>

namespace parity {

class FlashlightShadowTest {
public:
    using Picture = DecalBonesTest::Picture;
    using Screen = DecalBonesTest::Screen;
    struct Case {
        const char* name;
        float slopeBias, depthBias;
        float distance;     // of the light from the prop
        bool caster;
    };
    // What the shadow map took from the light on the prop, in 1/255 of the picture.
    struct Seen {
        size_t body = 0;        // pixels of the prop under the light
        double dark = 0;        // the light missing, on average
        double grain = 0;       // the difference between neighbours in what is missing, on average
    };

    FlashlightShadowTest(g64ms::IMaterialSystem& system, sr::IStudioRenderGMod& studio, Screen screen, int mapSize)
        : system_(system), studio_(studio), screen_(std::move(screen)), mapSize_(mapSize) {
        // As the client makes them (its shadow manager): no colour, and the depth on its own.
        const unsigned clamp = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT;
        system_.BeginRenderTargetAllocation();
        colour_ = system_.CreateNamedRenderTargetTextureEx2("_rt_ShadowDummy", mapSize, mapSize, RT_SIZE_OFFSCREEN, system_.GetNullTextureFormat(), MATERIAL_RT_DEPTH_NONE, clamp, 0);
        depth_ = system_.CreateNamedRenderTargetTextureEx2("_rt_ShadowDepthTexture_0", mapSize, mapSize, RT_SIZE_OFFSCREEN, system_.GetShadowDepthTextureFormat(), MATERIAL_RT_DEPTH_NONE, clamp, 0);
        system_.EndRenderTargetAllocation();
    }

    Seen run(const Case& test, sr::ModelFiles& files, sr::StudioHardwareData& hardware, const std::string& picturePath) {
        const auto& header = *reinterpret_cast<const sr::MdlHeader*>(files.mdl.data());
        const float size = header.hullMax.z - header.hullMin.z;
        const sr::Vec3 middle = {(header.hullMin.x + header.hullMax.x) / 2, (header.hullMin.y + header.hullMax.y) / 2, (header.hullMin.z + header.hullMax.z) / 2};
        const sr::Vec3 eye = {-size * 0.9f, 0, 0};
        const sr::Vec3 light = {-test.distance, -8.0f, 6.0f};    // beside the eye, as the client puts it
        const std::vector<sr::Matrix3x4> bones = placed(header, {middle.x, middle.y, -middle.z});
        const std::vector<sr::Matrix3x4> casterBones = placed(header, {middle.x - test.distance * 0.4f, middle.y - size * 0.35f, -middle.z});

        sr::DrawModelInfo info = {};
        info.studioHdr = files.mdl.data();
        info.hardwareData = &hardware;
        for (sr::Vec3& side : info.ambientCube) side = {0.1f, 0.1f, 0.1f};
        const auto draw = [&](const std::vector<sr::Matrix3x4>& at, int flags) {
            sr::DrawModelResults results = {};
            studio_.DrawModel(&results, info, const_cast<sr::Matrix3x4*>(at.data()), nullptr, nullptr, {0, 0, 0}, flags);
        };

        alignas(16) char flashlight[0x200] = {};
        auto* state = new (flashlight) FlashlightState_t();
        state->m_pSpotlightTexture = reinterpret_cast<ITexture*>(system_.FindTexture("vgui/white", "Other textures", true, 0));
        state->m_vecLightOrigin.Init(light.x, light.y, light.z);
        state->m_quatOrientation.Init(0, 0, 0, 1);
        state->m_NearZ = kNear;
        state->m_FarZ = kFar;
        state->m_fHorizontalFOVDegrees = state->m_fVerticalFOVDegrees = kFov;
        state->m_fConstantAtten = 1.0f;
        for (float& c : state->m_Color) c = 0.6f;
        state->m_flShadowSlopeScaleDepthBias = test.slopeBias;
        state->m_flShadowDepthBias = test.depthBias;
        state->m_flShadowMapResolution = static_cast<float>(mapSize_);

        const sr::Matrix4x4 projection = worldToTexture(light);
        const auto picture = [&](bool shadows) {
            state->m_bEnableShadows = shadows;
            g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
            if (shadows) {
                beginMap(*ctx, light, test);
                draw(bones, sr::kDrawShadowDepthTexture);
                if (test.caster) draw(casterBones, sr::kDrawShadowDepthTexture);
                endMap(*ctx);
            }
            screen_.look(eye);
            studio_.AddShadow(nullptr, nullptr, reinterpret_cast<sr::FlashlightState*>(flashlight), const_cast<sr::Matrix4x4*>(&projection), reinterpret_cast<sr::Texture*>(shadows ? depth_ : nullptr));
            draw(bones, sr::kDrawNoFlexes);
            studio_.ClearAllShadows();
            return screen_.read();
        };
        for (const bool shadows : {true, false}) picture(shadows);     // the first use loads the materials
        screen_.nextFrame();
        screen_.look(eye);
        const Picture empty = screen_.read();
        const Picture open = picture(false), shadowed = picture(true);
        if (!picturePath.empty()) save(picturePath, shadowed);
        if (measure) {
            // The time the GPU takes for many of the same draw (one as near as the last passes the depth test), the reading back of a picture included in both numbers.
            const auto timed = [&](const auto& pass) {
                constexpr int kDraws = 400;
                double best = 1e9;
                for (int round = 0; round < 5; ++round) {
                    screen_.nextFrame();
                    screen_.read();
                    const auto start = std::chrono::steady_clock::now();
                    pass(kDraws);
                    screen_.read();
                    best = (std::min)(best, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / kDraws);
                }
                return best;
            };
            g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
            for (const bool own : {false, true})
                std::printf("  shadow map, %-28s %.2f us a draw\n", own ? "the model's own material" : "depth material", timed([&](int draws) {
                    beginMap(*ctx, light, test);
                    if (own) studio_.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
                    while (draws-- > 0) draw(bones, sr::kDrawShadowDepthTexture);
                    endMap(*ctx);
                }));
            for (const bool shadows : {true, false}) {
                state->m_bEnableShadows = shadows;
                std::printf("  flashlight, %-28s %.2f us a draw\n", shadows ? "with the shadow map" : "without", timed([&](int draws) {
                    screen_.look(eye);
                    studio_.AddShadow(nullptr, nullptr, reinterpret_cast<sr::FlashlightState*>(flashlight), const_cast<sr::Matrix4x4*>(&projection), reinterpret_cast<sr::Texture*>(shadows ? depth_ : nullptr));
                    while (draws-- > 0) draw(bones, sr::kDrawNoFlexes);
                    studio_.ClearAllShadows();
                }));
            }
        }
        return compare(empty, open, shadowed);
    }

    bool measure = false;   // print what the draws cost

private:
    static constexpr float kNear = 4.0f, kFar = 750.0f, kFov = 45.0f;    // the player's flashlight

    void beginMap(g64ms::IMatRenderContext& ctx, const sr::Vec3& light, const Case& test) {
        ctx.SetShadowDepthBiasFactors(test.slopeBias, test.depthBias);
        ctx.PushRenderTargetAndViewport(colour_, depth_, 0, 0, mapSize_, mapSize_);
        ctx.ClearBuffers(false, true, false);
        look(ctx, light);
        // As the client does (0x309C10): no material, and the type in one byte of a register whose other bytes hold what was there before.
        constexpr int kSlot = 33, kLeftover = 0x5A5A5A00;
        const auto force = reinterpret_cast<void (*)(void*, void*, int)>((*reinterpret_cast<void***>(&studio_))[kSlot]);
        force(&studio_, nullptr, kLeftover | static_cast<int>(sr::OverrideType::DepthWrite));
    }
    void endMap(g64ms::IMatRenderContext& ctx) {
        studio_.ForcedMaterialOverride(nullptr, sr::OverrideType::Normal);
        ctx.PopRenderTargetAndViewport();
    }

    static std::vector<sr::Matrix3x4> placed(const sr::MdlHeader& header, const sr::Vec3& at) {
        const sr::BoneMatrix place = {{{-1, 0, 0, at.x}, {0, -1, 0, at.y}, {0, 0, 1, at.z}}};
        std::vector<sr::Matrix3x4> bones(static_cast<size_t>((std::max)(header.numBones, 1)));
        for (sr::Matrix3x4& bone : bones) std::memcpy(&bone, &place, sizeof place);
        return bones;
    }
    static void look(g64ms::IMatRenderContext& ctx, const sr::Vec3& from) {
        ctx.MatrixMode(MATERIAL_PROJECTION);
        ctx.LoadIdentity();
        ctx.PerspectiveX(kFov, 1.0f, kNear, kFar);
        ctx.MatrixMode(MATERIAL_VIEW);
        ctx.LoadIdentity();
        ctx.Rotate(-90, 1, 0, 0);
        ctx.Rotate(90, 0, 0, 1);
        ctx.Translate(-from.x, -from.y, -from.z);
        ctx.MatrixMode(MATERIAL_MODEL);
        ctx.LoadIdentity();
    }
    // The same view as look(): right is -y, up is +z, forward +x; into the map's 0 to 1 with the row 0 on top.
    static sr::Matrix4x4 worldToTexture(const sr::Vec3& from) {
        const float scale = 1.0f / std::tan(kFov * 3.14159265f / 360.0f), deep = kFar / (kFar - kNear);
        sr::Matrix4x4 m = {{{0.5f, -0.5f * scale, 0, 0}, {0.5f, 0, -0.5f * scale, 0}, {deep, 0, 0, -kNear * deep}, {1, 0, 0, 0}}};
        for (int r = 0; r < 4; ++r) m.m[r][3] -= m.m[r][0] * from.x + m.m[r][1] * from.y + m.m[r][2] * from.z;
        return m;
    }
    Seen compare(const Picture& empty, const Picture& open, const Picture& shadowed) const {
        const auto green = [&](const Picture& p, int x, int y) { return static_cast<int>(p[(static_cast<size_t>(y) * screen_.width + x) * 4 + 1]); };
        const auto body = [&](int x, int y) { return std::abs(green(open, x, y) - green(empty, x, y)) > 4; };
        Seen seen;
        size_t pairs = 0;
        for (int y = 0; y < screen_.height; ++y)
            for (int x = 0; x + 1 < screen_.width; ++x) {
                if (!body(x, y)) continue;
                const int missing = green(open, x, y) - green(shadowed, x, y);
                ++seen.body;
                seen.dark += missing;
                if (!body(x + 1, y)) continue;
                ++pairs;
                seen.grain += std::abs(missing - (green(open, x + 1, y) - green(shadowed, x + 1, y)));
            }
        if (seen.body) seen.dark /= static_cast<double>(seen.body);
        if (pairs) seen.grain /= static_cast<double>(pairs);
        return seen;
    }
    void save(const std::string& path, const Picture& picture) const {
        FILE* file = nullptr;
        if (fopen_s(&file, path.c_str(), "wb") || !file) return;
        std::fprintf(file, "P6 %d %d 255\n", screen_.width, screen_.height);
        for (size_t p = 0; p < picture.size(); p += 4) std::fwrite(&picture[p], 1, 3, file);
        std::fclose(file);
    }

    g64ms::IMaterialSystem& system_;
    sr::IStudioRenderGMod& studio_;
    Screen screen_;
    int mapSize_;
    g64ms::ITexture* colour_ = nullptr;
    g64ms::ITexture* depth_ = nullptr;
};

}   // namespace parity
