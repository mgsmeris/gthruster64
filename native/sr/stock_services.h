// What studiorender connects to on the material system the engine gave it (docs/studiorender-rewrite.md 4.1): the studio services of our own
// material system when it serves them, which record into the command stream its render thread executes; otherwise the stock-interface path,
// which carries every draw out at the call on the render context of any material system. The material, texture, decal and debug-draw
// services are the stock interface in both cases.
#pragma once
#include "a2_api.h"
#include "direct_path.h"
#include "geometry_api.h"

#include <memory>

namespace sr {

struct MaterialSystemServices {
    virtual ~MaterialSystemServices() = default;
    RenderFront* front = nullptr;
    GeometryService* geometry = nullptr;
    MaterialSource* materials = nullptr;
    DecalMaterials* decalMaterials = nullptr;
    TextureService* textures = nullptr;
    DirectPath* direct = nullptr;
    bool ownRenderer = false;       // front and geometry are the material system's own (G64StudioServices007), not the stock-interface path
};

// `materialSystem` is the IMaterialSystem of the engine's factory. Null when it is missing.
std::unique_ptr<MaterialSystemServices> connectMaterialSystem(void* materialSystem);

}   // namespace sr
