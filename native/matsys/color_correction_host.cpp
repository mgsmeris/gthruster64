#include "color_correction_host.h"

#include <cstdio>
#include <vector>

#include "bitmap/imageformat.h"

#include "diag.h"
#include "lightmaps.h"

namespace g64ms {

namespace {

constexpr int kNameBytes = 64;
constexpr const char* kTextureGroup = "Other textures";
constexpr int kBgrxBytes = 4;

}   // namespace

void* ShaderApiColorCorrectionHost::createLookupTexture(ColorCorrectionHandle handle) {
    char name[kNameBytes];
    std::snprintf(name, sizeof name, "ColorCorrection - %llu", static_cast<unsigned long long>(handle));
    return reinterpret_cast<void*>(api_.CreateTexture(kLookupEdge, kLookupEdge, kLookupEdge, IMAGE_FORMAT_BGRX8888, 1, 1, 0, name, kTextureGroup));
}

void ShaderApiColorCorrectionHost::destroyLookupTexture(void* texture) {
    if (texture) api_.DeleteTexture(handleOf(texture));
}

// One slice per blue value; a slice is green rows of red texels, the order of LookupIndex.
void ShaderApiColorCorrectionHost::uploadLookupTexture(void* texture, const Color24* table) {
    if (!texture) return;
    const TextureWriteScope scope(api_);
    api_.ModifyTexture(handleOf(texture));
    std::vector<uint8_t> slice(static_cast<size_t>(kLookupEdge) * kLookupEdge * kBgrxBytes);
    for (int z = 0; z < kLookupEdge; ++z) {
        const Color24* source = table + static_cast<size_t>(z) * kLookupEdge * kLookupEdge;
        for (int texel = 0; texel < kLookupEdge * kLookupEdge; ++texel) {
            uint8_t* destination = slice.data() + static_cast<size_t>(texel) * kBgrxBytes;
            destination[0] = source[texel].b;
            destination[1] = source[texel].g;
            destination[2] = source[texel].r;
            destination[3] = 0xFF;
        }
        api_.TexSubImage2D(0, 0, 0, 0, z, kLookupEdge, kLookupEdge, IMAGE_FORMAT_BGRX8888, kLookupEdge * kBgrxBytes, false, slice.data());
    }
}

// The D3D12 textures survive a device reset the system's tables are uploaded again after (RestoreTextures re-uploads them).
void ShaderApiColorCorrectionHost::releaseLookupTexture(void*) {}
void ShaderApiColorCorrectionHost::restoreLookupTexture(void*) {}

void ShaderApiColorCorrectionHost::bindLookupTexture(int slot, void* texture) {
    api_.SetStandardTextureHandle(static_cast<StandardTextureId_t>(TEXTURE_COLOR_CORRECTION_VOLUME_0 + slot), texture ? handleOf(texture) : INVALID_SHADERAPI_TEXTURE_HANDLE);
}

bool ShaderApiColorCorrectionHost::readLookupFile(const char* name, std::vector<uint8_t>& bytes) {
    std::vector<char> contents;
    if (!files_.read(name, contents)) return false;
    bytes.assign(contents.begin(), contents.end());
    return true;
}

void ShaderApiColorCorrectionHost::warn(const char* text) {
    Warn("%s", text);
}

}   // namespace g64ms
