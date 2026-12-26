// The materials the studio renderer draws depth with, for the overrides DepthWrite and SsaoDepthWrite: stock takes neither the material it is
// given nor the mesh's own, but one of sixteen of its own (made at 0x5CDA1), by what the mesh's material does, and copies into it what
// decides the outline: the alpha test's texture and the sway of the leaves (0x4787). For both kinds of IMaterial, the game's and ours.
// Game thread only.
#pragma once
#include <array>
#include <iterator>
#include <string>

#include "gmod/imaterial.h"
#include "sr/gmod/istudiorender_gmod.h"

namespace sr {

class DepthMaterials {
public:
    static constexpr char kShader[] = "DepthWrite";

    struct Kind {
        bool color, alphaTest, twoSided, sway;
        std::string name() const {
            const auto digit = [](bool on) { return on ? '1' : '0'; };
            return std::string(color ? "__ColorDepthWrite" : "__DepthWrite") + digit(alphaTest) + digit(twoSided) + digit(sway);
        }
        // Calls set(key, value) for the keys of the material, in stock's order.
        template <class Set>
        void keys(Set&& set) const {
            set("$no_fullbright", 1);
            set("$alphatest", int(alphaTest));
            set("$nocull", int(twoSided));
            set("$treesway", int(sway));
            set("$color_depth", int(color));
        }
    };

    bool made() const { return materials_[0] != nullptr; }

    // `create(kind)` makes one, without a reference for the caller; null where it cannot.
    template <class Create>
    void make(Create&& create) {
        for (const bool color : {false, true})
            for (const bool sway : {false, true})
                for (const bool alphaTest : {false, true})
                    for (const bool twoSided : {false, true}) {
                        const Kind kind{color, alphaTest, twoSided, sway};
                        g64ms::IMaterial*& slot = materials_[indexOf(kind)];
                        slot = create(kind);
                        if (slot) slot->IncrementReferenceCount();
                    }
    }

    void release() {
        for (g64ms::IMaterial*& material : materials_) {
            if (material) material->DecrementReferenceCount();
            material = nullptr;
        }
    }

    // The one that stands for `behind`, with its values copied after `prepare(chosen)`.
    template <class Prepare>
    g64ms::IMaterial* standFor(g64ms::IMaterial& behind, OverrideType type, Prepare&& prepare) const {
        static unsigned int baseTexture = 0, sway = 0;
        g64ms::IMaterialVar* texture = behind.FindVarFast("$basetexture", &baseTexture);
        const g64ms::IMaterialVar* treeSway = behind.FindVarFast("$treesway", &sway);
        const Kind kind{type == OverrideType::SsaoDepthWrite, behind.IsAlphaTested() && texture && texture->type() == g64ms::MATERIAL_VAR_TYPE_TEXTURE,
                        behind.IsTwoSided(), treeSway && treeSway->GetIntValueInternal() != 0};
        g64ms::IMaterial* depth = materials_[indexOf(kind)];
        if (!depth) return nullptr;
        prepare(*depth);
        if (kind.alphaTest) copyAlphaTest(behind, *texture, *depth);
        if (kind.sway) copySway(behind, *depth);
        return depth;
    }

private:
    static size_t indexOf(const Kind& kind) { return size_t(kind.color) << 3 | size_t(kind.alphaTest) << 2 | size_t(kind.twoSided) << 1 | size_t(kind.sway); }

    static void copyAlphaTest(g64ms::IMaterial& from, g64ms::IMaterialVar& texture, g64ms::IMaterial& to) {
        static unsigned int fromFrame = 0, fromReference = 0, fromTransform = 0, toTexture = 0, toFrame = 0, toReference = 0, toTransform = 0;
        if (g64ms::IMaterialVar* var = to.FindVarFast("$basetexture", &toTexture)) var->SetTextureValue(texture.GetTextureValue());
        const g64ms::IMaterialVar* frame = from.FindVarFast("$frame", &fromFrame);
        if (g64ms::IMaterialVar* var = to.FindVarFast("$frame", &toFrame); var && frame) var->SetIntValue(frame->GetIntValueInternal());
        const g64ms::IMaterialVar* reference = from.FindVarFast("$alphatestreference", &fromReference);
        if (g64ms::IMaterialVar* var = to.FindVarFast("$alphatestreference", &toReference); var && reference) var->SetFloatValue(reference->GetFloatValueInternal());
        g64ms::IMaterialVar* transform = from.FindVarFast("$basetexturetransform", &fromTransform);
        if (g64ms::IMaterialVar* var = to.FindVarFast("$basetexturetransform", &toTransform); var && transform) var->SetMatrixValue(transform->GetMatrixValue());
    }

    static void copySway(g64ms::IMaterial& from, g64ms::IMaterial& to) {
        static constexpr const char* kNames[] = {
            "$treeswayheight", "$treeswaystartheight", "$treeswayradius", "$treeswaystartradius", "$treeswayspeed", "$treeswayspeedhighwindmultiplier",
            "$treeswaystrength", "$treeswayscrumblespeed", "$treeswayscrumblestrength", "$treeswayscrumblefrequency", "$treeswayfalloffexp",
            "$treeswayscrumblefalloffexp", "$treeswayspeedlerpstart", "$treeswayspeedlerpend", "$treeswaystatic"};
        static unsigned int fromTokens[std::size(kNames)] = {}, toTokens[std::size(kNames)] = {};
        for (size_t i = 0; i < std::size(kNames); ++i) {
            const g64ms::IMaterialVar* source = from.FindVarFast(kNames[i], &fromTokens[i]);
            if (g64ms::IMaterialVar* var = to.FindVarFast(kNames[i], &toTokens[i]); var && source) var->SetFloatValue(source->GetFloatValueInternal());
        }
    }

    std::array<g64ms::IMaterial*, 16> materials_{};
};

}   // namespace sr
