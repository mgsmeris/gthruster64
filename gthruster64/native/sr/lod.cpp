#include "lod.h"

#include <algorithm>

namespace sr {

int computeModelLod(const StudioHardwareData& hardware, float unitSphereSize, float* metric) {
    const float value = unitSphereSize == 0.0f ? 0.0f : 100.0f / unitSphereSize;
    if (metric) *metric = value;
    const int count = hardware.numLods;
    if (count == 0) return 0;
    const int last = (hardware.lods[count - 1].switchPoint < 0.0f ? count - 1 : count) - 1;
    for (int lod = hardware.rootLod; lod < last; ++lod)
        if (value < hardware.lods[lod + 1].switchPoint) return lod;
    return last;
}

int resolveDrawLod(const StudioHardwareData& hardware, int requested, float unitSphereSize, float* metric) {
    if (requested == kLodShadow) return std::max(hardware.numLods - 1, 0);
    if (requested == kLodComputed) return computeModelLod(hardware, unitSphereSize, metric);
    return std::clamp(requested, hardware.rootLod, std::max(hardware.numLods - 1, hardware.rootLod));
}

}   // namespace sr
