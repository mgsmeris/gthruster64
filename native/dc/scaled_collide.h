// Scaled collision sets (docs/datacache-rewrite.md 3.4, 10.4). GetVCollideEx(handle, sync, scale) with a scale
// other than 1 returns a copy of the model's collision set with every solid rebuilt at that scale. The stock DLL
// builds the copy once per scale and keeps it on the entry until the entry's collision set is unloaded; this is
// that, read from CMDLCache::GetVCollideEx and the scaling function it calls.
//
// Scaling a solid goes through the physics module (IPhysicsCollision): the solid's triangles are read through a
// query model, every vertex is multiplied by the scale, one convex is made per original convex, and the convexes
// are joined into a new solid. The copy is allocated with tier0's allocator because the physics module frees it
// (VCollideUnload) with the same one.
#pragma once
#include "gmod/studio_gmod.h"

#include <memory>
#include <vector>

namespace g64dc {

struct ScaledCollide;

class ScaledCollideSet {
public:
    explicit ScaledCollideSet(void* physics) : physics_(physics) {}
    ~ScaledCollideSet() { clear(); }
    ScaledCollideSet(const ScaledCollideSet&) = delete;
    ScaledCollideSet& operator=(const ScaledCollideSet&) = delete;

    // The copy made for exactly this scale, or null.
    const VCollideImage* find(float scale) const;
    // Builds and keeps the copy for `scale`; null when the memory could not be had. A solid the physics module could
    // not rebuild is a null entry of the copy, as in the stock DLL.
    const VCollideImage* add(const VCollideImage& source, float scale);
    // The sum of `measure` over every copy.
    template <class Measure>
    int measure(Measure&& each) const;
    // Unloads every copy through the physics module.
    void clear();

private:
    std::vector<const VCollideImage*> images() const;
    void* physics_;
    std::vector<ScaledCollide*> copies_;
};

template <class Measure>
int ScaledCollideSet::measure(Measure&& each) const {
    int total = 0;
    for (const VCollideImage* set : images()) total += each(*set);
    return total;
}

}   // namespace g64dc
