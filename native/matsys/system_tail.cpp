#include "system_tail.h"

namespace g64ms {

void SystemTail::flushIfRenderQueueTooLarge() {
    if (!host_.renderQueueTooLarge()) return;
    host_.message("Render queue too large, flushing! (This is super slow you shouldn't render so much stuff.)\n");
    host_.waitForRenderQueue();
    host_.flushRenderQueue();
}

IMaterial* SystemTail::errorMaterialRealTimeVersion() {
    Material* error = materials_.errorMaterial();
    return error ? error->GetRealTimeVersion() : nullptr;
}

void SystemTail::clearMissing(bool unloadUnreferenced) {
    materials_.clearMissing();
    if (!unloadUnreferenced) return;

    if (host_.unloadTestEnabled()) {
        std::vector<Material*> unreferenced;
        for (MaterialHandle handle = materials_.first(); handle != kInvalidMaterial; handle = materials_.next(handle)) {
            Material* material = materials_.at(handle);
            if (material != materials_.errorMaterial() && material->GetReferenceCount() == 0) unreferenced.push_back(material);
        }
        for (Material* material : unreferenced) materials_.destroy(material);
    }
    if (host_.threadMode() != 0) host_.message("GMOD_ClearMissing during multicore!\n");
    host_.uncacheUnusedMaterials();
}

}   // namespace g64ms
