#include "var_block.h"

#include "material.h"

namespace g64ms {

VarBlock* VarBlockPool::take() {
    if (spare_.empty()) return nullptr;
    VarBlock* block = spare_.back();
    spare_.pop_back();
    return block;
}

bool VarBlockPool::give(VarBlock* block) {
    if (closed_.load(std::memory_order_relaxed) || spare_.size() >= kMaxSpare) return false;
    spare_.push_back(block);
    return true;
}

VarBlockPool::~VarBlockPool() {
    for (VarBlock* block : spare_) delete block;
}

VarBlock* VarBlock::capture(Material& material, TextureServices& textures) {
    const std::shared_ptr<VarBlockPool>& pool = material.blockPool();
    const size_t count = material.varCount();
    VarBlock* block = pool->take();
    if (block && block->vars_.size() != count) {
        delete block;
        block = nullptr;
    }
    if (!block) {
        block = new VarBlock(textures);
        block->vars_.reserve(count);
        block->pointers_.reserve(count);
        for (size_t index = 0; index < count; ++index) {
            const MaterialVar* source = material.varAt(index);
            auto copy = std::make_unique<MaterialVar>(source->GetName(), source->GetNameAsSymbol(), nullptr);
            block->pointers_.push_back(copy.get());
            block->vars_.push_back(std::move(copy));
        }
    }
    block->references_ = 1;
    block->lastBuffer = ~0ull;
    block->home_ = pool;
    for (size_t index = 0; index < count; ++index) {
        MaterialVar& copy = *block->vars_[index];
        copy.assignValue(*material.varAt(index));
        if (ITexture* texture = copy.storedTexture(); texture && texture != kLocalCubemapTexture) {
            textures.retain(texture);
            block->heldTextures_.push_back(texture);
        }
    }
    return block;
}

void VarBlock::release() {
    if (--references_ != 0) return;
    dropTextures();
    // The pool outlives this call even when the block held its last reference.
    const std::shared_ptr<VarBlockPool> home = std::move(home_);
    if (home && home->give(this)) return;
    delete this;
}

void VarBlock::dropTextures() {
    for (ITexture* texture : heldTextures_) textures_.release(texture);
    heldTextures_.clear();
}

VarBlock::~VarBlock() { dropTextures(); }

}   // namespace g64ms
