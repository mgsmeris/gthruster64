// The quad behind IShaderUtil::DrawClearBufferQuad: sa12 asks for it when a clear has to obey the stencil state (the
// hardware clear ignores the stencil buffer). The stock material system draws it with the "BufferClearObeyStencil"
// shader of stdshader_dx9.dll, which has three switches ($CLEARCOLOR, $CLEARALPHA, $CLEARDEPTH) and writes only the
// channels it is asked to; one material per combination of the three.
#pragma once
#include <array>
#include <cstdint>

#include "immediate_context.h"
#include "material_dict.h"

namespace g64ms {

class ClearBufferQuad {
public:
    // Makes the eight materials in `materials` (not precached: the first draw does that on the drawing thread).
    explicit ClearBufferQuad(MaterialDict& materials);
    ClearBufferQuad(const ClearBufferQuad&) = delete;
    ClearBufferQuad& operator=(const ClearBufferQuad&) = delete;
    ~ClearBufferQuad();

    void draw(ImmediateContext& context, uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool clearColour, bool clearAlpha, bool clearDepth);

private:
    static constexpr size_t kCombinations = 8;
    std::array<Material*, kCombinations> materials_{};
};

}   // namespace g64ms
