#include "material_names.h"

#include "gmod/studio_gmod.h"

#include <algorithm>
#include <cstring>
#include <set>

namespace g64dc {
namespace {

constexpr size_t kTextureStride = 64;   // mstudiotexture_t on disk
constexpr size_t kMaxNameBytes = 260;
constexpr size_t kMaxTextures = 4096;
constexpr size_t kMaxDirectories = 256;

// The NUL terminated string at `offset`, or empty when it is outside the header or unterminated within the limit.
std::string stringAt(const ByteView& view, size_t offset) {
    if (offset >= view.size()) return {};
    const size_t available = std::min(kMaxNameBytes, view.size() - offset);
    const char* text = reinterpret_cast<const char*>(view.data()) + offset;
    const size_t length = strnlen(text, available);
    return length == available ? std::string() : std::string(text, length);
}

std::string withForwardSlashes(std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    return name;
}

}   // namespace

std::vector<std::string> materialNames(const uint8_t* header, size_t size) {
    const ByteView view(header, size);
    const size_t textureCount = std::min<size_t>(static_cast<size_t>(std::max(view.i32(hdr::NumTextures), 0)), kMaxTextures);
    const size_t directoryCount = std::min<size_t>(static_cast<size_t>(std::max(view.i32(hdr::NumCdTextures), 0)), kMaxDirectories);
    const size_t textureTable = static_cast<size_t>(view.i32(hdr::TextureIndex));
    const size_t directoryTable = static_cast<size_t>(view.i32(hdr::CdTextureIndex));

    std::vector<std::string> directories;
    for (size_t i = 0; i < directoryCount && view.contains(directoryTable + i * 4, 4); ++i)
        directories.push_back(withForwardSlashes(stringAt(view, view.u32(directoryTable + i * 4))));

    std::vector<std::string> names;
    std::set<std::string> seen;
    const auto add = [&](std::string name) {
        if (!name.empty() && seen.insert(name).second) names.push_back(std::move(name));
    };
    for (size_t i = 0; i < textureCount; ++i) {
        const size_t entry = textureTable + i * kTextureStride;
        if (!view.contains(entry, kTextureStride)) break;
        const int64_t nameOffset = static_cast<int64_t>(entry) + view.i32(entry);   // relative to the texture entry
        const std::string texture = nameOffset < 0 ? std::string() : withForwardSlashes(stringAt(view, static_cast<size_t>(nameOffset)));
        if (texture.empty()) continue;
        if (texture.front() == '/') {
            add(texture.substr(1));
            continue;
        }
        for (const std::string& directory : directories) add(directory + texture);
    }
    return names;
}

}   // namespace g64dc
