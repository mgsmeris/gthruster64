// The texture library wired for the material system: the search paths files are read from, the copy-queue uploader,
// the streaming texture system and the TextureServices over them, all on the device sa12 draws with.
// The library's headers stay out of this one so that code built on the SDK headers can hold a stack.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "shader_services.h"

namespace g64ms {

class TextureStack {
public:
    // `searchPaths` are directories and "*_dir.vpk" packs in lookup order. Null when the texture system cannot start.
    static std::unique_ptr<TextureStack> create(const std::vector<std::string>& searchPaths);
    ~TextureStack();
    TextureStack(const TextureStack&) = delete;
    TextureStack& operator=(const TextureStack&) = delete;

    TextureServices& services();
    // Waits until every started load has been uploaded and published; false on timeout.
    bool settle(uint32_t timeoutMs);
    // Starts a new frame of streaming and applies finished uploads.
    void beginFrame();
    void releaseUnusedHandles();

    // The average colour of a file texture's smallest mip, as stored (0..1, sRGB-encoded for colour textures),
    // read straight from the file. False when the file is missing or cannot be decoded.
    bool averageColour(const char* name, float rgba[4]) const;
    // Whether a loaded texture failed to load (it draws as the error stand-in).
    bool failed(const char* name) const;

    uint64_t imports() const;
    uint64_t retargets() const;

private:
    struct Impl;
    explicit TextureStack(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}   // namespace g64ms
