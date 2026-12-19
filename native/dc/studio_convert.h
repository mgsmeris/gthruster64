// What the stock loader does to a .mdl before it hands the header to the engine (docs/datacache-rewrite.md,
// section 9, Q1): the version conversion of the SDK's studio.h, an empty studiohdr2_t appended to a model
// without one, the flex controllers' global index cleared, and the flexes-converted flag. The model's cache
// handle, which the stock loader also stores in the header, is passed in.
//
// Pure function of the file bytes and the handle; it runs on a worker.
#pragma once
#include "gmod/imdlcache_gmod.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace g64dc {

enum class HeaderError {
    None,
    NotAStudioFile,   // "Model %s not a .MDL format file!"
    Truncated,        // a header or table that does not fit the file
};

// Builds the in-memory header image of the model whose file bytes are given. Returns None and the image,
// or the reason the file is refused.
HeaderError buildStudioHeaderImage(const uint8_t* file, size_t fileSize, MdlHandle handle, std::vector<uint8_t>& image);

}   // namespace g64dc
