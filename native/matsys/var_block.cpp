#include "var_block.h"

#include "material.h"

namespace g64ms {

VarBlock* VarBlockPool::take() {
    if (spare_.empty()) return nullptr;
    VarBlock* block = spare_.back();
    spare_.pop_back();
    ++out_;
    lowSpare_ = (std::min)(lowSpare_, spare_.size());
    return block;
}

bool VarBlockPool::give(VarBlock* block) {
    const size_t keep = std::clamp(peakOut_, kMinSpare, kMaxSpare);
    if (closed_.load(std::memory_order_relaxed) || spare_.size() >= keep) {
        --out_;
        return false;
    }
    --out_;
    spare_.push_back(block);
    if (++gives_ >= kTrimEvery) trim();
    return true;
}

void VarBlockPool::trim() {
    gives_ = 0;
    const size_t unused = (std::min)(lowSpare_, spare_.size());
    const size_t excess = unused > kMinSpare ? (unused - kMinSpare) / 2 : 0;
    for (size_t i = 0; i < excess; ++i) {
        delete spare_.back();
        spare_.pop_back();
    }
    peakOut_ = peakOut_ > excess ? peakOut_ - excess : 0;
    lowSpare_ = spare_.size();
}

VarBlockPool::~VarBlockPool() {
    for (VarBlock* block : spare_) delete block;
}

VarBlock* VarBlock::capture(Material& material, TextureServices& textures, bool withMaterials) {
    const std::shared_ptr<VarBlockPool>& pool = material.blockPool();
    const size_t count = material.varCount();
    VarBlock* block = pool->take();
    if (block && block->size() != count) {
        pool->noteDeleted();
        delete block;
        block = nullptr;
    }
    if (!block) {
        pool->noteMade();
        block = new VarBlock(textures);
        block->vars_ = std::make_unique<MaterialVar[]>(count);
        block->pointers_.reserve(count);
        for (size_t index = 0; index < count; ++index) {
            block->vars_[index].takeName(*material.varAt(index));
            block->pointers_.push_back(&block->vars_[index]);
        }
    }
    block->references_ = 1;
    block->lastBuffer = ~0ull;
    block->home_ = pool;
    block->state_ = material.sharedRenderState();
    for (size_t index = 0; index < count; ++index) {
        MaterialVar& copy = block->vars_[index];
        copy.assignValue(*material.varAt(index));
        if (ITexture* texture = copy.storedTexture(); texture && texture != kLocalCubemapTexture) {
            textures.retain(texture);
            block->heldTextures_.push_back(texture);
        }
        if (copy.storedMaterial()) {
            if (withMaterials) block->holdMaterial(copy);
            else copy.replaceMaterial(nullptr);
        }
    }
    return block;
}

// A material whose vars are not there leaves the copy without one, as a shader reads them unasked.
void VarBlock::holdMaterial(MaterialVar& copy) {
    Material* held = static_cast<Material*>(static_cast<IMaterialInternal*>(copy.storedMaterial()));
    if (Material* page = held->subRectPage()) held = page;
    if (held->varCount() == 0) return copy.replaceMaterial(nullptr);
    HeldMaterial& entry = heldMaterials_.emplace_back();
    entry.vars = capture(*held, textures_, false);
    entry.shown = std::make_unique<Material>(held->dict(), held->nameString(), held->GetTextureGroupName(), true);
    entry.shown->showParams(entry.vars->params(), entry.vars->size());
    copy.replaceMaterial(entry.shown.get());
}

void VarBlock::release() {
    if (--references_ != 0) return;
    dropHeld();
    // The pool outlives this call even when the block held its last reference.
    const std::shared_ptr<VarBlockPool> home = std::move(home_);
    if (home && home->give(this)) return;
    delete this;
}

bool VarBlock::askBindings() {
    bool asked = false;
    for (ITexture* texture : heldTextures_) asked |= textures_.askBinding(texture);
    for (const HeldMaterial& material : heldMaterials_) asked |= material.vars->askBindings();
    return asked;
}

void VarBlock::makeBindings() {
    for (ITexture* texture : heldTextures_) textures_.makeBindings(texture);
    for (const HeldMaterial& material : heldMaterials_) material.vars->makeBindings();
}

void VarBlock::dropHeld() {
    for (ITexture* texture : heldTextures_) textures_.release(texture);
    heldTextures_.clear();
    for (const HeldMaterial& material : heldMaterials_) material.vars->release();
    heldMaterials_.clear();
    state_.reset();
}

VarBlock::~VarBlock() { dropHeld(); }

}   // namespace g64ms
