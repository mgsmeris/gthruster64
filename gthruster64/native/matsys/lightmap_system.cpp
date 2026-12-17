#include "lightmap_system.h"

#include <algorithm>
#include <cmath>

#include "diag.h"
#include "gmod/imaterial.h"

namespace g64ms {

namespace {

constexpr float kLightmapGamma = 1.0f / 2.2f;

IMaterialInternal* materialOf(const void* material) {
    return static_cast<IMaterialInternal*>(static_cast<IMaterial*>(const_cast<void*>(material)));
}

uint8_t encode(float value) {
    return static_cast<uint8_t>(std::pow(std::clamp(value, 0.0f, 1.0f), kLightmapGamma) * 255.0f + 0.5f);
}

// One texel: a colour above 1 keeps its hue (scaled by its largest channel), as an LDR lightmap cannot hold more.
void writeTexel(uint8_t* destination, const float* source) {
    float scale = 1.0f;
    const float largest = (std::max)({source[0], source[1], source[2]});
    if (largest > 1.0f) scale = 1.0f / largest;
    destination[0] = encode(source[0] * scale);
    destination[1] = encode(source[1] * scale);
    destination[2] = encode(source[2] * scale);
    destination[3] = 255;
}

}   // namespace

LightmapSystem::LightmapSystem(LightmapPages& pages, int maxTextureWidth, int maxTextureHeight)
    : pages_(pages), layout_(*this, maxTextureWidth, maxTextureHeight) {}

void LightmapSystem::pageRange(const void* material, int firstPage, int lastPage) {
    materialOf(material)->SetMinLightmapPageID(firstPage);
    materialOf(material)->SetMaxLightmapPageID(lastPage);
}

void LightmapSystem::usesWhiteLightmap(const void* material) {
    if (material) materialOf(material)->SetNeedsWhiteLightmap(true);
}

void LightmapSystem::warn(const char* message, int width, int height) { Warn("LightmapSystem: %s (%d x %d)\n", message, width, height); }

void LightmapSystem::beginAllocation() {
    pages_.releaseAll();
    layout_.begin();
}

int LightmapSystem::allocate(int width, int height, int offset[2], IMaterial* material) { return layout_.allocate(width, height, offset, material); }
int LightmapSystem::allocateWhite(IMaterial* material) { return layout_.allocateWhite(material); }

void LightmapSystem::endAllocation() {
    layout_.end();
    for (int page = 0; page <= layout_.pageCount(); ++page) {   // the map's pages, then the dynamic page
        int width = 0, height = 0;
        layout_.pageSize(page, width, height);
        pages_.allocatePage(width, height);
    }
}

int LightmapSystem::allocateDynamic(int size[2], int offset[2], int frameId) { return layout_.allocateDynamic(size, offset, frameId); }

void LightmapSystem::sortInfo(void* info) const {
    struct Entry {
        void* material;
        int page;
    };
    auto* entries = static_cast<Entry*>(info);
    const std::vector<LightmapSortInfo>& sorted = layout_.sortInfo();
    for (int id = 0; id < layout_.sortIdCount(); ++id) {
        const bool known = id < static_cast<int>(sorted.size());
        entries[id].material = known ? const_cast<void*>(sorted[static_cast<size_t>(id)].material) : nullptr;
        entries[id].page = known ? sorted[static_cast<size_t>(id)].lightmapPage : 0;
    }
}

bool LightmapSystem::update(int page, const int size[2], const int offset[2], const float* image, const float* bump1, const float* bump2, const float* bump3) {
    const int width = size[0], height = size[1];
    if (width <= 0 || height <= 0 || !image) return false;
    const bool bumped = bump1 && bump2 && bump3;
    const int images = bumped ? 4 : 1;
    std::vector<uint8_t> block(static_cast<size_t>(width) * images * height * 4);
    const size_t rowBytes = static_cast<size_t>(width) * images * 4;
    for (int y = 0; y < height; ++y) {
        uint8_t* row = block.data() + static_cast<size_t>(y) * rowBytes;
        for (int x = 0; x < width; ++x) {
            const size_t texel = (static_cast<size_t>(y) * width + x) * 4;
            writeTexel(row + static_cast<size_t>(x) * 4, image + texel);
            if (!bumped) continue;
            const float* bumps[3] = {bump1 + texel, bump2 + texel, bump3 + texel};
            float scaled[3][3];
            for (int channel = 0; channel < 3; ++channel) {
                const float average = (bumps[0][channel] + bumps[1][channel] + bumps[2][channel]) * (1.0f / 3.0f);
                const float ratio = average != 0.0f ? image[texel + channel] / average : 0.0f;
                for (int direction = 0; direction < 3; ++direction) scaled[direction][channel] = bumps[direction][channel] * ratio;
            }
            for (int direction = 0; direction < 3; ++direction)
                writeTexel(row + (static_cast<size_t>(width) * (direction + 1) + x) * 4, scaled[direction]);
        }
    }
    ++updates_;
    return pages_.updateRect(page, offset[0], offset[1], width * images, height, block.data(), rowBytes);
}

}   // namespace g64ms
