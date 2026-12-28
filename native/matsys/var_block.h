// VarBlock: the variables of one material as they were when a draw was recorded (section 3.5 of
// docs/materialsystem-rewrite.md). The game thread's proxies and Lua keep changing a material's live variables; a
// shader that draws later, on the render thread, must read the values the game meant for that draw, and must never
// touch an object another thread is writing. So a bind records a pointer to an immutable copy.
//
// A block is made when the material's variables changed since the last block, shared by every bind of that
// material until they change again, and kept alive by the material and by every buffer that uses it. It is created,
// counted and destroyed on the game thread; the render thread only reads (and its shaders write) the copies.
//
// A material with a proxy changes at nearly every bind, so its blocks are reused: a block whose last reference is given
// back waits in the material's pool, and the next capture copies into it only what the material's variables got since
// the block was filled (Material::varWrittenSince). A block a shader wrote into while it drew is filled anew.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "material_var.h"
#include "render_state.h"
#include "shader_services.h"

namespace g64ms {

class Material;
class VarBlock;

// The spare blocks of one material. take and give are the game thread's. A material whose proxies change a variable on every draw
// captures one block per draw, and up to three frames of them are in flight: the pool keeps as many spares as were out at once
// (at least kMinSpare, at most kMaxSpare), so a busy view reuses its blocks instead of building and freeing them every frame.
// Every kTrimEvery blocks given back, half the spares that stayed unused since the last look are freed and the peak lowered by
// as many, so a quieter view gives the memory back.
// The material closes its pool when its list of variables
// changes or it is destroyed, which a load job may do while blocks of the old list are still in recorded frames: close only stops
// the pool from keeping blocks, and those given back afterwards delete themselves. The spare ones go with the pool, which lives
// until the material and every block in use have let go of it.
class VarBlockPool {
public:
    static constexpr size_t kMinSpare = 32;
    static constexpr size_t kMaxSpare = 4096;

    VarBlockPool() = default;
    ~VarBlockPool();
    VarBlockPool(const VarBlockPool&) = delete;
    VarBlockPool& operator=(const VarBlockPool&) = delete;

    VarBlock* take();
    // A block made for this pool because it had no spare.
    void noteMade() { peakOut_ = (std::max)(peakOut_, ++out_); }
    // A block of this pool deleted instead of kept.
    void noteDeleted() { --out_; }
    // False when the pool is closed or full: the block is not kept (the caller deletes it).
    bool give(VarBlock* block);
    void close() { closed_.store(true, std::memory_order_relaxed); }   // any thread

private:
    std::vector<VarBlock*> spare_;
    void trim();
    static constexpr size_t kTrimEvery = 4096;   // blocks given back between looks at spares nobody took
    size_t out_ = 0;       // blocks of this pool alive outside spare_
    size_t peakOut_ = 0;   // the most that were alive outside spare_ at once, lowered again by trim
    size_t lowSpare_ = 0;  // the fewest spares since the last trim: that many were never needed
    size_t gives_ = 0;
    std::atomic<bool> closed_{false};
};

class VarBlock {
public:
    // The variables of `material` as they are now, in a spare block of its pool when there is one. The block holds a reference on
    // each texture a variable names and gives it back through `textures` with its last reference.
    // The result holds one reference, which the caller owns.
    // A var that holds a material gets one in the copy whose GetShaderParams are copies as well, made now: a shader that draws with
    // that material's vars ($translucent_material of ShadowBuild, stdshader_dx9 0x49433) sees them as they were for the draw.
    static VarBlock* capture(Material& material, TextureServices& textures) { return capture(material, textures, true); }

    void addRef() { ++references_; }
    void release();
    // The serial of the last render buffer that took a reference for its use of this block.
    uint64_t lastBuffer = ~0ull;
    // The material's change id when the variables were copied (Material::publishVars); the caches a shader fills while it draws go by it.
    uint32_t changeId = 0;
    VarBlock(const VarBlock&) = delete;
    VarBlock& operator=(const VarBlock&) = delete;

    // The array a shader's DrawElements receives: the copies, in the order of the material's variables.
    IMaterialVar** params() { return pointers_.data(); }
    // What a draw with this block reads: the copies, their change id and the shader state the material had.
    DrawValues drawValues() { return {pointers_.data(), changeId, state_.get()}; }
    size_t size() const { return pointers_.size(); }
    // Whether a texture of the block has no handles yet (TextureServices::askBinding): the caller then has makeBindings run on the
    // drawing thread before the block's first draw.
    bool askBindings();
    void makeBindings();

private:
    friend class VarBlockPool;

    explicit VarBlock(TextureServices& textures) : textures_(textures) {}
    ~VarBlock();
    static VarBlock* capture(Material& material, TextureServices& textures, bool withMaterials);
    void copyVar(size_t index, const MaterialVar& source);
    void holdMaterial(MaterialVar& copy);
    void dropHeld();

    int references_ = 1;

    TextureServices& textures_;
    std::shared_ptr<VarBlockPool> home_;   // where the block waits after its last reference; null once it is there
    std::unique_ptr<MaterialVar[]> vars_;   // in one piece: a material's first bind makes them on the game thread
    std::vector<IMaterialVar*> pointers_;
    std::atomic<bool> written_{false};      // by a shader, on any drawing thread, since the block was filled
    uint32_t filledAt_ = 0;                 // the material's change id then
    std::vector<uint16_t> holdingVars_;     // which copies name a texture or a material, in order
    std::vector<ITexture*> heldTextures_;
    std::shared_ptr<ShaderRenderState> state_;
    // The vars of the materials the vars hold, and what stands for each of those materials in the copies.
    struct HeldMaterial {
        VarBlock* vars = nullptr;
        std::unique_ptr<Material> shown;
    };
    std::vector<HeldMaterial> heldMaterials_;
};

}   // namespace g64ms
