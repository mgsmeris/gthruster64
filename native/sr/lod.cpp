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

int farModelLod(const StudioHardwareData& hardware, int requested, float unitSphereSize) {
    if (requested < 0 || unitSphereSize <= 0.0f) return requested;   // the shadow LOD and a computed one stay the caller's
    const float metric = 100.0f / unitSphereSize;
    const float scale = std::clamp(metric / kFarLodStart, 1.0f, 2.0f);
    return std::max(requested, computeModelLod(hardware, unitSphereSize / scale, nullptr));
}

bool coversLessThanOnePixel(float unitSphereSize, float radius) { return radius * unitSphereSize < 1.0f; }
bool coversLessThan(float unitSphereSize, float radius, float pixels) { return radius * unitSphereSize < pixels; }

}   // namespace sr
