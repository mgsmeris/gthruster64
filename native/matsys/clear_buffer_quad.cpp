#include "clear_buffer_quad.h"

#include <cstdio>
#include <string>
#include <vector>

namespace g64ms {

namespace {

constexpr const char* kShaderName = "BufferClearObeyStencil";

size_t combination(bool clearColour, bool clearAlpha, bool clearDepth) {
    return (clearColour ? 1u : 0u) | (clearAlpha ? 2u : 0u) | (clearDepth ? 4u : 0u);
}

}   // namespace

ClearBufferQuad::ClearBufferQuad(MaterialDict& materials) {
    for (size_t index = 0; index < kCombinations; ++index) {
        char text[192];
        const int length = std::snprintf(text, sizeof text, "\"%s\"\n{\n\t\"$CLEARCOLOR\" \"%d\"\n\t\"$CLEARALPHA\" \"%d\"\n\t\"$CLEARDEPTH\" \"%d\"\n}\n",
                                         kShaderName, index & 1 ? 1 : 0, index & 2 ? 1 : 0, index & 4 ? 1 : 0);
        auto source = std::make_unique<VmtDoc>();
        source->parseOwned(std::vector<char>(text, text + length));
        const std::string name = "g64/clearbuffer" + std::to_string(index);
        materials_[index] = materials.create(name, std::move(source));
        if (materials_[index]) materials_[index]->IncrementReferenceCount();
    }
}

ClearBufferQuad::~ClearBufferQuad() {
    for (Material* material : materials_)
        if (material) material->DecrementReferenceCount();
}

void ClearBufferQuad::draw(ImmediateContext& context, uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool clearColour, bool clearAlpha, bool clearDepth) {
    Material* material = materials_[combination(clearColour, clearAlpha, clearDepth)];
    if (material) context.drawClipSpaceQuad(*material, r, g, b, a);
}

}   // namespace g64ms
