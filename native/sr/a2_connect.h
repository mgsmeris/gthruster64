// How studiorender.dll finds the renderer's part of the A2 services (docs/studiorender-rewrite.md 4.1): the material system serves this
// name through the factory the engine hands to Connect, in the render modes that have a render thread. The other services of a2_api.h
// (materials, textures, decals, debug draws) are the stock interface of the material system and studiorender makes them itself.
#pragma once
#include "a2_api.h"

namespace sr {

// The number goes up with every change of the classes behind it: a studiorender.dll beside a g64render.dll of another version gets no
// answer then, and draws through the stock interfaces instead of calling through the wrong slots.
constexpr const char kStudioServicesName[] = "G64StudioServices005";

// Plain pointers, so nothing crosses the DLL border but the abstract classes of a2_api.h and geometry_api.h. The objects live as long as
// the material system does; they work once its device exists (the first BeginFrame of the engine).
struct StudioServiceSet {
    RenderFront* front;
    GeometryService* geometry;
};

// Without a render thread the material system serves this name instead: a bind that leaves out the material's proxies. The drawer has run
// them where stock runs them, before the draw is recorded; the interface's Bind would run them at the wrong time.
constexpr const char kPlainBindName[] = "G64PlainBind001";

struct PlainBind {
    void (*bind)(void* renderContext, void* material);   // IMatRenderContext*, IMaterial*
};

}   // namespace sr
