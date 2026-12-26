// Part of moduletest: what the static prop pass (propdraw.h) asks our studio renderer for each model of an array, with real models and
// materials: the answer has to follow the materials, and the time of many models in many passes.
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <vector>

#include "KeyValues.h"
#include "gmod/imaterialsystem.h"
#include "../sr/gmod/istudiorender_gmod.h"
#include "../sr/prop_pass.h"

namespace parity {

class PropPassTest {
public:
    using Check = std::function<void(bool ok, const char* what)>;
    struct Prop {
        sr::DrawModelInfo info;
        g64ms::IMaterial* material;   // the model's first
        int materials;
    };

    PropPassTest(sr::PropPass& pass, Check check) : pass_(pass), check_(std::move(check)) {}

    // Between BeginFrame and EndFrame. Makes one material's proxies come and go.
    void run(const std::vector<Prop>& props) {
        if (props.empty()) return check_(false, "there are static props to go through");
        const auto single = std::find_if(props.begin(), props.end(), [&](const Prop& prop) { return prop.materials == 1 && pass_.proxiesOf(prop.info.hardwareData) == sr::PropPass::Proxies::None; });
        if (single == props.end()) return check_(false, "there is a prop with one material");
        const Prop& first = *single;
        const auto now = [&] { return pass_.proxiesOf(first.info.hardwareData); };
        const auto give = [&](bool proxy) {
            auto* tree = new ::KeyValues("VertexLitGeneric");
            tree->SetString("$basetexture", "vgui/white");
            if (proxy) tree->FindKey("Proxies", true)->FindKey("G64Prop", true)->SetFloat("value", 0.0f);
            first.material->SetShaderAndParams(reinterpret_cast<g64ms::KeyValues*>(tree));
            first.material->Refresh();
        };
        give(false);
        const bool none = now() == sr::PropPass::Proxies::None && now() == sr::PropPass::Proxies::None;
        give(true);
        const bool some = now() == sr::PropPass::Proxies::Counted && now() == sr::PropPass::Proxies::Counted;
        first.material->Refresh();
        const bool same = now() == sr::PropPass::Proxies::Counted;
        give(false);
        const bool gone = now() == sr::PropPass::Proxies::None;
        if (!(none && some && same && gone)) std::printf("    without %d, with %d, refreshed %d, without again %d\n", none, some, same, gone);
        check_(none && some && same && gone, "what a model's proxies are follows its material");

        constexpr int kPasses = 400;
        for (int warm = 0; warm < 3; ++warm) draw(props);
        size_t counted = 0;
        const double asked = best([&] {
            for (int pass = 0; pass < kPasses; ++pass)
                for (const Prop& prop : props) counted += pass_.proxiesOf(prop.info.hardwareData) == sr::PropPass::Proxies::Counted;
        });
        const double white = best([&] {
            for (int pass = 0; pass < kPasses; ++pass)
                for (const Prop& prop : props) counted += pass_.holdsWhite(prop.info.hardwareData, prop.info.skin);
        });
        const double drawn = best([&] { draw(props); });
        const double models = static_cast<double>(props.size());
        std::printf("  prop pass over %zu models: %.1f ns a model for its proxies, %.1f ns for its colour, %.0f ns a draw (%zu)\n", props.size(), asked * 1000.0 / kPasses / models,
                    white * 1000.0 / kPasses / models, drawn * 1000.0 / kDrawPasses / models, counted % 2);
    }

private:
    static constexpr int kDrawPasses = 4, kDrawFlags = 8;

    void draw(const std::vector<Prop>& props) {
        static constexpr float kHome[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        for (int pass = 0; pass < kDrawPasses; ++pass) {
            pass_.begin();
            for (const Prop& prop : props) pass_.draw(&prop.info, kHome, kDrawFlags);
            pass_.end();
        }
    }
    static double best(const std::function<void()>& work) {
        double least = 1e12;
        for (int round = 0; round < 10; ++round) {
            const auto start = std::chrono::steady_clock::now();
            work();
            least = (std::min)(least, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        }
        return least;
    }

    sr::PropPass& pass_;
    Check check_;
};

}   // namespace parity
