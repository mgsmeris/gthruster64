// The serving side of G64MaterialSystem001 (g64_material_ext.h): warms materials and textures through the backend for callers on any thread.
#pragma once
#include <atomic>
#include <shared_mutex>

#include "g64_material_ext.h"
#include "render_backend.h"

namespace g64ms {

class PrefetchService final : public IG64MaterialSystem {
public:
    // The backend must stay valid until detach returns (a call in progress finishes first).
    void attach(RenderBackend& backend);
    void detach();

    void PrefetchMaterial(const char* name, G64Priority priority) override;
    void PrefetchTexture(const char* name, G64Priority priority) override;
    void SetLoadPoint(void (*point)()) override { loadPoint_.store(point, std::memory_order_release); }

    // Game thread, between two items of a long load step.
    void reachLoadPoint() const {
        if (void (*point)() = loadPoint_.load(std::memory_order_acquire)) point();
    }

private:
    std::shared_mutex mutex_;   // backend_: held shared for the whole of a call, so callers do not wait for each other's files
    RenderBackend* backend_ = nullptr;
    std::atomic<void (*)()> loadPoint_{nullptr};
};

}   // namespace g64ms
