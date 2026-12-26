// $lightmap of a material before one of its meshes is drawn, for the studio renderer with and without a render thread. Game thread.
#pragma once
#include "../sr/draw_vars.h"
#include "material.h"
#include "material_var.h"

namespace g64ms {

// Every mesh of every draw comes here, nearly always with nothing to write: a write makes the material's next bind copy its variables.
// `find` as in sr::storeLightmap.
template <class Find>
void writeLightmap(Material& material, ITexture* texture, Find&& find) {
    if (material.holdsLightmap(texture)) return;
    MaterialVar* var = material.lightmapVar();
    if (var && (texture ? var->storedTexture() != texture : var->IsDefined())) sr::storeLightmap(*var, texture, find);
    material.noteLightmap(texture);
}

}   // namespace g64ms
