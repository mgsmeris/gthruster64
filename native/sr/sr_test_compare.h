// Compares two published models and counts the material references one has to hold, for the offline tests.
#pragma once
#include "model_finish.h"

#include <algorithm>

namespace sr::test {

// The references a published model has to hold on its materials: one on each for every LOD that is loaded, as stock's LoadModel
// takes them (0x1800633FC).
inline int materialHoldsOf(StudioHardwareData& hardware) {
    const HardwareModel* model = hardwareModelOf(&hardware);
    const auto used = std::count_if(model->materials.begin(), model->materials.end(), [](void* material) { return material != nullptr; });
    return static_cast<int>(used) * (hardware.numLods - hardware.rootLod);
}

inline bool sameHardwareData(StudioHardwareData& a, StudioHardwareData& b) {
    if (a.rootLod != b.rootLod || a.numLods != b.numLods || a.numStudioMeshes != b.numStudioMeshes) return false;
    HardwareModel* left = hardwareModelOf(&a);
    HardwareModel* right = hardwareModelOf(&b);
    for (int l = a.rootLod; l < a.numLods; ++l) {
        const LodGeometry& x = left->lodGeometry[static_cast<size_t>(l)];
        const LodGeometry& y = right->lodGeometry[static_cast<size_t>(l)];
        if (x.geometries.size() != y.geometries.size() || x.groups.size() != y.groups.size() || x.ranges.size() != y.ranges.size() ||
            x.flexDeltas.size() != y.flexDeltas.size() || x.decalBoneRemap != y.decalBoneRemap)
            return false;
        for (size_t r = 0; r < x.ranges.size(); ++r)
            if (x.ranges[r].baseVertex != y.ranges[r].baseVertex || x.ranges[r].firstIndex != y.ranges[r].firstIndex || x.ranges[r].indexCount != y.ranges[r].indexCount) return false;
        if (a.lods[l].switchPoint != b.lods[l].switchPoint || a.lods[l].numMaterials != b.lods[l].numMaterials) return false;
        for (int t = 0; t < a.lods[l].numMaterials; ++t)
            if (a.lods[l].materials[t] != b.lods[l].materials[t] || a.lods[l].materialFlags[t] != b.lods[l].materialFlags[t]) return false;
    }
    return left->eyes.size() == right->eyes.size();
}

}   // namespace sr::test
