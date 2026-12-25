// The engine's file system as the material system tests see it: the game's packs, plus a few generated materials (g64test/...).
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "fs/vpk.h"
#include "gmod/imaterialsystem.h"

namespace {

std::string lower(std::string text) {
    for (char& c : text) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

constexpr const char* kReferenceTextures[] = {"nature/sandfloor009a", "nature/rockfloor005a", "dev/dev_measuregeneric01", "concrete/forest_road01"};

// g64test/tint0 .. tint63: flat unlit materials, white texture times a colour whose channels are bits 0-2 of the number, so each
// draws exactly 0 or 255 per channel.
constexpr int kTintCount = 64;
constexpr bool tintChannel(int tint, int channel) { return ((tint >> channel) & 1) != 0; }

// The engine's file system as the material system sees it: the game's packs, plus a few generated materials.
class FakeFileSystem final : public g64ms::BaseFileSystemSlots {
public:
    bool mount(const std::string& root) {
        for (const char* pack : {"garrysmod\\garrysmod_dir.vpk", "garrysmod\\fallbacks_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                                 "sourceengine\\hl2_textures_dir.vpk", "sourceengine\\hl2_pak_dir.vpk"}) {
            std::string error;
            if (auto archive = g64fs::VpkArchive::mount(root + pack, error)) archives_.push_back(std::move(archive));
        }
        return !archives_.empty();
    }
    int Read(void* output, int size, void* file) override {
        File& f = *static_cast<File*>(file);
        const size_t count = (std::min)(static_cast<size_t>(size), f.bytes.size() - f.position);
        std::memcpy(output, f.bytes.data() + f.position, count);
        f.position += count;
        return static_cast<int>(count);
    }
    int Write(const void*, int, void*) override { return 0; }
    void* Open(const char* fileName, const char*, const char*) override {
        auto file = std::make_unique<File>();
        if (!load(lower(fileName), file->bytes)) return nullptr;
        return file.release();
    }
    void Close(void* file) override { delete static_cast<File*>(file); }
    void Seek(void* file, int position, int seekType) override {
        File& f = *static_cast<File*>(file);
        const long long base = seekType == 0 ? 0 : seekType == 1 ? static_cast<long long>(f.position) : static_cast<long long>(f.bytes.size());
        f.position = static_cast<size_t>((std::max)(0LL, (std::min)(base + position, static_cast<long long>(f.bytes.size()))));
    }
    unsigned int Tell(void* file) override { return static_cast<unsigned int>(static_cast<File*>(file)->position); }
    unsigned int SizeByName(const char* fileName, const char*) override {
        std::vector<char> bytes;
        return load(lower(fileName), bytes) ? static_cast<unsigned int>(bytes.size()) : 0;
    }
    unsigned int SizeByHandle(void* file) override { return static_cast<unsigned int>(static_cast<File*>(file)->bytes.size()); }

private:
    struct File {
        std::vector<char> bytes;
        size_t position = 0;
    };
    bool load(const std::string& path, std::vector<char>& bytes) {
        constexpr std::string_view kFlat = "materials/g64test/flat.vmt";
        if (path == kFlat) {
            // opaque red wherever it is drawn: white texture times the red colour, no lighting
            static constexpr std::string_view kText = "\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"vgui/white\"\n\t\"$color\" \"[1 0 0]\"\n}\n";
            bytes.assign(kText.begin(), kText.end());
            return true;
        }
        constexpr std::string_view kTwoSided = "materials/g64test/twosided.vmt";
        if (path == kTwoSided) {
            static constexpr std::string_view kText = "\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"vgui/white\"\n\t\"$nocull\" 1\n\t\"$alphatest\" 1\n}\n";
            bytes.assign(kText.begin(), kText.end());
            return true;
        }
        constexpr std::string_view kLit = "materials/g64test/lit.vmt";
        if (path == kLit) {
            static constexpr std::string_view kText = "\"VertexLitGeneric\"\n{\n\t\"$basetexture\" \"vgui/white\"\n}\n";
            bytes.assign(kText.begin(), kText.end());
            return true;
        }
        // envmapldr, envmaphdr: a cubemap whose two files the game ships; envmapmissing*: one with neither file
        constexpr std::string_view kEnvmapPrefix = "materials/g64test/envmap";
        if (path.compare(0, kEnvmapPrefix.size(), kEnvmapPrefix) == 0) {
            const char* cubemap = path.find("missing") == std::string::npos ? "engine/defaultcubemap" : "g64test/nocubemap";
            const std::string text = std::string("\"VertexLitGeneric\"\n{\n\t\"$basetexture\" \"vgui/white\"\n\t\"$envmap\" \"") + cubemap + "\"\n}\n";
            bytes.assign(text.begin(), text.end());
            return true;
        }
        constexpr std::string_view kCorrection = "materials/g64test/cc.vmt";
        if (path == kCorrection) {
            // the stock colour-correction pass over the frame buffer copy (_rt_FullFrameFB) with one lookup; the weights are set per draw
            static constexpr std::string_view kText = "\"ColorCorrection\"\n{\n\t\"$use_fb_texture\" 1\n\t\"$num_lookups\" 1\n\t\"$weight_default\" 0\n\t\"$weight0\" 0\n}\n";
            bytes.assign(kText.begin(), kText.end());
            return true;
        }
        constexpr std::string_view kTintPrefix = "materials/g64test/tint";
        if (path.compare(0, kTintPrefix.size(), kTintPrefix) == 0) {
            const int tint = std::atoi(path.c_str() + kTintPrefix.size());
            if (tint < 0 || tint >= kTintCount) return false;
            char text[128];
            const int length = std::snprintf(text, sizeof text, "\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"vgui/white\"\n\t\"$color\" \"[%d %d %d]\"\n}\n",
                                             tintChannel(tint, 0), tintChannel(tint, 1), tintChannel(tint, 2));
            bytes.assign(text, text + length);
            return true;
        }
        constexpr std::string_view kPrefix = "materials/g64test/unlit";
        if (path.compare(0, kPrefix.size(), kPrefix) == 0) {
            const size_t index = static_cast<size_t>(std::atoi(path.c_str() + kPrefix.size()));
            if (index >= std::size(kReferenceTextures)) return false;
            const std::string text = std::string("\"UnlitGeneric\"\n{\n\t\"$basetexture\" \"") + kReferenceTextures[index] + "\"\n}\n";
            bytes.assign(text.begin(), text.end());
            return true;
        }
        for (const auto& archive : archives_) {
            const g64fs::PackEntryId entry = archive->find(path);
            if (entry == g64fs::kNoPackEntry) continue;
            bytes.resize(static_cast<size_t>(archive->entrySize(entry)));
            return g64fs::readEntry(*archive, entry, reinterpret_cast<uint8_t*>(bytes.data()));
        }
        return false;
    }
    std::vector<std::shared_ptr<g64fs::VpkArchive>> archives_;
};

FakeFileSystem g_files;

int refs(g64ms::IMaterial* material) { return static_cast<g64ms::IMaterialInternal*>(material)->GetReferenceCount(); }

void* engineFactory(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (!std::strcmp(name, "VFileSystem022") || !std::strcmp(name, "VBaseFileSystem011")) return static_cast<g64ms::BaseFileSystemSlots*>(&g_files);
    return nullptr;
}

}   // namespace
