// What a model draw writes into the variables of its material besides colour and eyes. For both kinds of IMaterial, the game's and ours.
// Lua reads the values after the draw. Game thread only.
#pragma once
#include "gmod/imaterial.h"
#include "../render/textures/gmod_interfaces.h"

namespace sr {

inline constexpr char kLightmapGroup[] = "Lightmaps";

// $lightmap before a bind (stock 0x4C40): the draw's lightmap. A draw without one leaves a texture of a file that is there, finds the one a
// text names (`find` returns it or null) and takes anything else away: a prop's lightmap is a procedural texture.
template <class Find>
void storeLightmap(g64ms::IMaterialVar& var, g64ms::ITexture* lightmap, Find&& find) {
    if (!lightmap && var.type() == g64ms::MATERIAL_VAR_TYPE_TEXTURE) {
        if (!reinterpret_cast<g64tex::gmod::ITexture*>(var.GetTextureValue())->IsProcedural()) return;
    } else if (!lightmap && var.type() == g64ms::MATERIAL_VAR_TYPE_STRING) {
        if (const char* name = var.GetStringValue()) lightmap = find(name);
    }
    if (lightmap) var.SetTextureValue(lightmap);
    else var.SetUndefined();
}


}   // namespace sr
