// The serving side of G64MaterialSystem001 (g64_material_ext.h): warms materials and textures through the backend for callers on any thread.
#pragma once
#include <mutex>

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

private:
    std::mutex mutex_;
    RenderBackend* backend_ = nullptr;
};

}   // namespace g64ms
