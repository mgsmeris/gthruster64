#include "prefetch_service.h"

#include <mutex>

namespace g64ms {

namespace {
// The groups the stock engine gives a material and a texture nobody classified.
constexpr const char* kMaterialGroup = "Other textures";
constexpr const char* kTextureGroup = "Other textures";
}   // namespace

void PrefetchService::attach(RenderBackend& backend) {
    std::lock_guard lock(mutex_);
    backend_ = &backend;
}

void PrefetchService::detach() {
    std::lock_guard lock(mutex_);
    backend_ = nullptr;
}

void PrefetchService::PrefetchMaterial(const char* name, G64Priority priority) {
    std::shared_lock lock(mutex_);
    if (backend_) backend_->materials().prefetch(name, kMaterialGroup, priority);
}

void PrefetchService::PrefetchTexture(const char* name, G64Priority) {
    std::shared_lock lock(mutex_);
    if (backend_) backend_->textures().prefetch(name, kTextureGroup);
}

}   // namespace g64ms
