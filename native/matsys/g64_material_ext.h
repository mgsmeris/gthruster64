// G64MaterialSystem001: what our other modules ask of the material system. The name is unknown to stock code, so a game with the stock
// material system never answers it and the callers keep their synchronous path.
//
// The classes are compiled by us on both sides of each call, so this is a plain abstract class. Slot 0 is the one the datacache calls
// (dc/gmod/g64_ext.h IG64MaterialSystem has the same first method); the slots after it are ours.
#pragma once
#include "../core/g64core.h"

namespace g64ms {

constexpr const char* kMaterialExtensionName = "G64MaterialSystem001";

class IG64MaterialSystem {
public:
    // Any thread, best a worker: reads the .vmt before it returns. `name` is what FindMaterial takes ("brick/wall"): the material is
    // made and its load job queued with `priority`, so that the FindMaterial that follows finds it loaded or loading. A name without a
    // .vmt is ignored, and a .vmt with a key containing $ignorez, mistakes or a missing include is left to that FindMaterial.
    virtual void PrefetchMaterial(const char* name, G64Priority priority) = 0;
    // Any thread, returns at once. `name` is what FindTexture takes, without "materials/" and ".vtf".
    virtual void PrefetchTexture(const char* name, G64Priority priority) = 0;
    // `point` (null: none) is called on the game thread between two materials of CacheUsedMaterials, the long material load of a
    // map: the in-game module draws the loading screen there (loadscreen.h). It must not run while the call is in progress.
    virtual void SetLoadPoint(void (*point)()) = 0;

protected:
    ~IG64MaterialSystem() = default;
};

}   // namespace g64ms
