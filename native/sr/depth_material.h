// The material a mesh writes its depth with while a depth override is set (ForcedMaterialOverride types 2 and 3: the shadow map of a
// flashlight, and the depth pass of ambient occlusion). Stock (studiorender 0x4793 to 0x4AF3) takes one of eight materials it makes itself
// (0x5CD86 to 0x5D90F), whatever material came with the override: the client gives none. The mesh's own material chooses which, and
// lends it what an alpha test and swaying leaves need.
//
// Templates for both kinds of IMaterial, the game's and ours. Game thread only.
#pragma once
#include <array>
#include <iterator>
#include <string>
#include <utility>

namespace sr {

struct DepthMaterialKind {
    static constexpr int kCount = 16;
    bool alphaTest = false, noCull = false, treeSway = false;
    bool colour = false;    // type 3: the depth goes into the colour target

    int index() const { return colour * 8 + alphaTest * 4 + noCull * 2 + treeSway; }
    static DepthMaterialKind at(int index) { return {(index & 4) != 0, (index & 2) != 0, (index & 1) != 0, (index & 8) != 0}; }

    static constexpr char kShader[] = "DepthWrite";
    // Its name, as "__DepthWrite010" and "__ColorDepthWrite010".
    std::string name() const {
        return std::string(colour ? "__ColorDepthWrite" : "__DepthWrite") + (alphaTest ? '1' : '0') + (noCull ? '1' : '0') + (treeSway ? '1' : '0');
    }
    // Its keys; each value is 0 or 1.
    std::array<std::pair<const char*, bool>, 5> keys() const {
        return {{{"$no_fullbright", true}, {"$alphatest", alphaTest}, {"$nocull", noCull}, {"$treesway", treeSway}, {"$color_depth", colour}}};
    }
};

template <class Material>
DepthMaterialKind depthMaterialKind(Material& mesh, bool colour) {
    constexpr int kTextureType = 3;     // MATERIAL_VAR_TYPE_TEXTURE
    static unsigned int textureToken = 0, swayToken = 0;
    auto* texture = mesh.FindVarFast("$basetexture", &textureToken);
    auto* sway = mesh.FindVarFast("$treesway", &swayToken);
    return {mesh.IsAlphaTested() && texture && static_cast<int>(texture->type()) == kTextureType, mesh.IsTwoSided(), sway && sway->GetIntValueInternal() != 0, colour};
}

// The variables of the mesh's material that its depth depends on, into the depth material of that kind.
template <class Material>
void lendDepthVars(Material& mesh, Material& depth, const DepthMaterialKind& kind) {
    const auto lend = [&](const char* name, unsigned int& token, auto copy) {
        auto* from = mesh.FindVarFast(name, &token);
        auto* to = depth.FindVarFast(name, &token);
        if (from && to) copy(*from, *to);
    };
    const auto number = [](auto& from, auto& to) { to.SetFloatValue(from.GetFloatValueInternal()); };
    if (kind.alphaTest) {
        static unsigned int tokens[4] = {};
        lend("$basetexture", tokens[0], [](auto& from, auto& to) { to.SetTextureValue(from.GetTextureValue()); });
        lend("$frame", tokens[1], [](auto& from, auto& to) { to.SetIntValue(from.GetIntValueInternal()); });
        lend("$AlphaTestReference", tokens[2], number);
        lend("$basetexturetransform", tokens[3], [](auto& from, auto& to) { to.SetMatrixValue(from.GetMatrixValue()); });
    }
    if (kind.treeSway) {
        static constexpr const char* kNames[] = {"$treeswayheight", "$treeswaystartheight", "$treeswayradius", "$treeswaystartradius", "$treeswayspeed",
                                                 "$treeswayspeedhighwindmultiplier", "$treeswaystrength", "$treeswayscrumblespeed", "$treeswayscrumblestrength",
                                                 "$treeswayscrumblefrequency", "$treeswayfalloffexp", "$treeswayscrumblefalloffexp", "$treeswayspeedlerpstart",
                                                 "$treeswayspeedlerpend", "$treeswaystatic"};
        static unsigned int tokens[std::size(kNames)] = {};
        for (size_t i = 0; i < std::size(kNames); ++i) lend(kNames[i], tokens[i], number);
    }
}

}   // namespace sr
