// The render target stack of a render context: SetRenderTarget, PushRenderTargetAndViewport and PopRenderTargetAndViewport
// replace and restore a render target together with its viewport. The game thread keeps one to answer GetRenderTarget
// and GetViewport at once; the render thread keeps its own to know what to send to the shader API. Both run the same
// rules, so the two stay in step.
//
// Rules, from the stock CMatRenderContextBase and checked against the call patterns of the game:
//  - the bottom level is the back buffer and cannot be popped;
//  - pushing a texture sets the viewport to the texture's whole size, or to the one given;
//  - setting colour target 0 resets the viewport to the new target's size (as a Direct3D 9 target change does);
//  - a push without arguments copies the top level.
#pragma once
#include <vector>

#include "shader_services.h"

namespace g64ms {

class RenderTargetStack {
public:
    static constexpr int kMaxTargets = 4;

    struct Level {
        ITexture* colour[kMaxTargets] = {};
        ITexture* depth = nullptr;   // an explicit depth texture; null takes the colour target's own or the shared buffer
        int viewport[4] = {};        // x, y, width, height
    };

    RenderTargetStack(TextureServices& textures, int backWidth, int backHeight) : textures_(textures) { reset(backWidth, backHeight); }

    // The back buffer changed size: the stack starts again with the one level that names it.
    void reset(int backWidth, int backHeight) {
        backWidth_ = backWidth;
        backHeight_ = backHeight;
        levels_.assign(1, Level{});
        levels_[0].viewport[2] = backWidth;
        levels_[0].viewport[3] = backHeight;
    }

    const Level& top() const { return levels_.back(); }
    size_t depth() const { return levels_.size(); }

    void setTarget(int id, ITexture* texture) {
        if (id < 0 || id >= kMaxTargets) return;
        Level& level = levels_.back();
        level.colour[id] = texture;
        if (id != 0) return;
        level.viewport[0] = level.viewport[1] = 0;
        sizeOf(texture, level.viewport[2], level.viewport[3]);
        level.depth = nullptr;
    }
    void setViewport(int x, int y, int width, int height) {
        int* viewport = levels_.back().viewport;
        viewport[0] = x;
        viewport[1] = y;
        viewport[2] = width;
        viewport[3] = height;
    }
    void push() { levels_.push_back(levels_.back()); }
    void push(ITexture* colour) {
        int width = 0, height = 0;
        sizeOf(colour, width, height);
        push(colour, nullptr, 0, 0, width, height);
    }
    void push(ITexture* colour, ITexture* depth, int x, int y, int width, int height) {
        Level level;
        level.colour[0] = colour;
        level.depth = depth;
        level.viewport[0] = x;
        level.viewport[1] = y;
        level.viewport[2] = width;
        level.viewport[3] = height;
        levels_.push_back(level);
    }
    // False when only the bottom level is left.
    bool pop() {
        if (levels_.size() == 1) return false;
        levels_.pop_back();
        return true;
    }

    // The size of the target a texture (or null: the back buffer) names.
    void sizeOf(ITexture* texture, int& width, int& height) const {
        if (texture) textures_.actualSize(texture, width, height);
        else {
            width = backWidth_;
            height = backHeight_;
        }
    }

private:
    TextureServices& textures_;
    int backWidth_ = 0, backHeight_ = 0;
    std::vector<Level> levels_;
};

}   // namespace g64ms
