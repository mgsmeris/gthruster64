// VarBlock: the variables of one material as they were when a draw was recorded (section 3.5 of
// docs/materialsystem-rewrite.md). The game thread's proxies and Lua keep changing a material's live variables; a
// shader that draws later, on the render thread, must read the values the game meant for that draw, and must never
// touch an object another thread is writing. So a bind records a pointer to an immutable copy.
//
// A block is made when the material's variables changed since the last block, shared by every bind of that
// material until they change again, and kept alive by the material and by every buffer that uses it. It is created,
// counted and destroyed on the game thread; the render thread only reads (and its shaders write) the copies.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "material_var.h"
#include "shader_services.h"

namespace g64ms {

class Material;

class VarBlock {
public:
    // Copies every variable of `material`. The block holds a reference on each texture a variable names and gives
    // it back through `textures` when it is destroyed.
    // The result holds one reference, which the caller owns.
    static VarBlock* capture(const Material& material, TextureServices& textures);

    void addRef() { ++references_; }
    void release() {
        if (--references_ == 0) delete this;
    }
    // The serial of the last render buffer that took a reference for its use of this block.
    uint64_t lastBuffer = ~0ull;
    VarBlock(const VarBlock&) = delete;
    VarBlock& operator=(const VarBlock&) = delete;

    // The array a shader's DrawElements receives: the copies, in the order of the material's variables.
    IMaterialVar** params() { return pointers_.data(); }
    size_t size() const { return vars_.size(); }

private:
    explicit VarBlock(TextureServices& textures) : textures_(textures) {}
    ~VarBlock();

    int references_ = 1;

    TextureServices& textures_;
    std::vector<std::unique_ptr<MaterialVar>> vars_;
    std::vector<IMaterialVar*> pointers_;
    std::vector<ITexture*> heldTextures_;
};

}   // namespace g64ms
