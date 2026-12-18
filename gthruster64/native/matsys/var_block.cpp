#include "var_block.h"

#include "material.h"

namespace g64ms {

VarBlock* VarBlock::capture(const Material& material, TextureServices& textures) {
    VarBlock* block = new VarBlock(textures);
    const size_t count = material.varCount();
    block->vars_.reserve(count);
    block->pointers_.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        MaterialVar* source = material.varAt(index);
        // The copy has no owner while it is filled, so copying does not report a change on the material.
        auto copy = std::make_unique<MaterialVar>(source->GetName(), source->GetNameAsSymbol(), nullptr);
        copy->CopyFrom(source);
        if (ITexture* texture = copy->GetTextureValue()) {
            textures.retain(texture);
            block->heldTextures_.push_back(texture);
        }
        block->pointers_.push_back(copy.get());
        block->vars_.push_back(std::move(copy));
    }
    return block;
}

VarBlock::~VarBlock() {
    for (ITexture* texture : heldTextures_) textures_.release(texture);
}

}   // namespace g64ms
