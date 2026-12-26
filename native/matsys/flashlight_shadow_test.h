// A flashlight's shadow map on a prop (moduletest, shadows=1): the shadow a second prop casts on it, and the lit side of the prop
// itself, which has to stay as clean as without a shadow map. Each case is one picture with the map and one without.
#pragma once
#include "decal_bones_test.h"

#include <cstdint>
#include <cstdio>
#include <functional>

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
        double step = 0, jump = 0;  // what a pixel changes with each small step of the light: on average, and at most
    };
    struct GpuTime {
        double milliseconds = 0;    // in all passes
        uint64_t frames = 0;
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

    Seen run(const Case& test, sr::ModelFiles& files, sr::StudioHardwareData& hardware, const std::string& picturePath, int moves) {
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
        FlashlightState_t* state = lightState(flashlight, light, test);

        sr::Matrix4x4 projection = worldToTexture(light);
        const auto picture = [&](bool shadows, bool newMap = true) {
            state->m_bEnableShadows = shadows;
            g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
            if (shadows && newMap) {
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
        Seen seen = compare(empty, open, shadowed);
        // The light goes sideways by about a tenth of a texel at a time, over the same shadow map.
        Picture before = shadowed;
        for (int move = 1; move <= moves; ++move) {
            projection = worldToTexture({light.x, light.y + 0.01f * static_cast<float>(move), light.z});
            screen_.nextFrame();
            const Picture now = picture(true, false);
            const auto [mean, most] = change(before, now, seen.body);
            seen.step += mean / moves;
            seen.jump = (std::max)(seen.jump, most);
            before = now;
        }
        return seen;
    }

    // Prints the graphics card's time for a prop whose front fills the picture, for each number of flashlights on it.
    void cost(sr::ModelFiles& files, sr::StudioHardwareData& hardware) {
        const auto& header = *reinterpret_cast<const sr::MdlHeader*>(files.mdl.data());
        const float size = header.hullMax.z - header.hullMin.z, front = (header.hullMin.x - header.hullMax.x) / 2;
        const sr::Vec3 at = {(header.hullMin.x + header.hullMax.x) / 2, (header.hullMin.y + header.hullMax.y) / 2, -(header.hullMin.z + header.hullMax.z) / 2};
        const std::vector<sr::Matrix3x4> bones = placed(header, at),
                                         casterBones = placed(header, {at.x - 24.0f, at.y + (header.hullMax.y - header.hullMin.y) * 0.5f, at.z});
        const sr::Vec3 light = {front - 60.0f, -8.0f, 6.0f};
        const Case bias = {"cost", 2.0f, 0.0001f, 60.0f, true};
        // How much of the picture is the edge of a shadow, by how near the eye is to one.
        struct View { const char* name; float distance, side; bool caster; };
        for (const View& view : {View{"lit", 0.2f * size, 0, false}, {"some shadow", 0.2f * size, 0, true}, {"mostly an edge", 0.03f * size, 0, true}}) {
            const sr::Vec3 eye = {front - view.distance, view.side, 0};
            sr::DrawModelInfo info = {};
            info.studioHdr = files.mdl.data();
            info.hardwareData = &hardware;
            const auto draw = [&](const std::vector<sr::Matrix3x4>& at, int flags) {
                sr::DrawModelResults results = {};
                studio_.DrawModel(&results, info, const_cast<sr::Matrix3x4*>(at.data()), nullptr, nullptr, {0, 0, 0}, flags);
            };
            g64ms::IMatRenderContext* ctx = system_.GetRenderContext();
            beginMap(*ctx, light, bias);
            draw(bones, sr::kDrawShadowDepthTexture);
            if (view.caster) draw(casterBones, sr::kDrawShadowDepthTexture);
            endMap(*ctx);
            alignas(16) char flashlight[0x200] = {};
            FlashlightState_t* state = lightState(flashlight, light, bias);
            const sr::Matrix4x4 projection = worldToTexture(light);
            const auto timed = [&](int lights, bool shadows) {
                state->m_bEnableShadows = shadows;
                const auto frames = [&](uint64_t wanted) {
                    const GpuTime start = gpuTime();
                    GpuTime now = start;
                    while (now.frames - start.frames < wanted) {
                        screen_.look(eye);
                        for (int i = 0; i < lights; ++i)
                            studio_.AddShadow(nullptr, nullptr, reinterpret_cast<sr::FlashlightState*>(flashlight), const_cast<sr::Matrix4x4*>(&projection), reinterpret_cast<sr::Texture*>(shadows ? depth_ : nullptr));
                        draw(bones, sr::kDrawNoFlexes);
                        studio_.ClearAllShadows();
                        screen_.nextFrame();
                        now = gpuTime();
                    }
                    return (now.milliseconds - start.milliseconds) / static_cast<double>(now.frames - start.frames);
                };
                frames(20);     // the clocks of the card go up, and the frames of the last measurement are through
                double best = 1e9;
                for (int round = 0; round < 5; ++round) best = (std::min)(best, frames(40));
                return best;
            };
            const double unlit = timed(0, false);
            for (const int lights : {1, 4}) {
                const double without = timed(lights, false), with = timed(lights, true);
                std::printf("  cost %dx%d, %-14s %d flashlight%s %.3f ms, and %.3f for the shadow\n", screen_.width, screen_.height, view.name, lights,
                            lights == 1 ? ": " : "s:", without - unlit, with - without);
            }
        }
    }

    std::function<GpuTime()> gpuTime;     // of all frames so far; cost() needs it

private:
    static constexpr float kNear = 4.0f, kFar = 750.0f, kFov = 45.0f;    // the player's flashlight

    FlashlightState_t* lightState(char* memory, const sr::Vec3& light, const Case& test) {
        auto* state = new (memory) FlashlightState_t();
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
        return state;
    }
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
    // The difference between two pictures: over the prop's pixels on average, and the largest.
    static std::pair<double, double> change(const Picture& a, const Picture& b, size_t body) {
        double sum = 0, most = 0;
        for (size_t p = 1; p < a.size(); p += 4) {
            const double d = std::abs(static_cast<int>(a[p]) - static_cast<int>(b[p]));
            sum += d;
            most = (std::max)(most, d);
        }
        return {body ? sum / static_cast<double>(body) : 0, most};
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
