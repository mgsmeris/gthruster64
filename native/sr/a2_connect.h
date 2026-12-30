// How studiorender.dll finds the renderer's part of the A2 services (docs/studiorender-rewrite.md 4.1): the material system serves this
// name through the factory the engine hands to Connect, in the render modes that have a render thread. The other services of a2_api.h
// (materials, textures, decals, debug draws) are the stock interface of the material system and studiorender makes them itself.
#pragma once
#include "a2_api.h"

namespace sr {

// The number goes up with every change of the classes behind it: a studiorender.dll beside a g64render.dll of another version gets no
// answer then, and draws through the stock interfaces instead of calling through the wrong slots.
constexpr const char kStudioServicesName[] = "G64StudioServices014";

// Plain pointers, so nothing crosses the DLL border but the abstract classes of a2_api.h and geometry_api.h. The objects live as long as
// the material system does; they work once its device exists (the first BeginFrame of the engine).
struct StudioServiceSet {
    RenderFront* front;
    GeometryService* geometry;
};

// Without a render thread the material system serves this name instead: a bind that leaves out the material's proxies. The drawer has run
// them where stock runs them, before the draw is recorded; the interface's Bind would run them at the wrong time. All binds of a draw are
// prepared before the first is carried out, so a material that changes from mesh to mesh keeps its values for each of them.
constexpr const char kPlainBindName[] = "G64PlainBind003";

struct PlainBind {
    void* system;                                                  // the first argument of the others
    void* (*keepValues)(void* system, void* material);             // the material's variables as they are now
    // `values` null: as they are now. `glint`, for an eye with kept values: the texture its $glint gets.
    void (*bind)(void* system, void* renderContext, void* material, void* values, void* glint);
    void (*unbind)(void* system, void* material);                  // after the draws of a bind with values
    void (*dropValues)(void* system, void* values);
    void (*setLightmap)(void* system, void* material, void* texture);   // RenderFront::setLightmap and readsModelMatrix
    bool (*readsModelMatrix)(void* material);
};

}   // namespace sr
