// Reads files through the search paths of fs/ (loose directories and VPK packs) as ByteSources, so
// the texture code can read a VTF's byte ranges straight out of a pack without copying the file.
#pragma once
#include "byte_source.h"
#include "../../fs/path.h"
#include "../../fs/search_paths.h"

namespace g64tex {

// A file inside a pack: the preload bytes first, then the data in the pack's chunk file.
class PackFileSource final : public ByteSource {
public:
    PackFileSource(std::shared_ptr<g64fs::VpkArchive> pack, const g64fs::VpkEntry& entry) : pack_(std::move(pack)), entry_(entry) {}

    uint64_t size() const override { return pack_->entrySize(entry_); }

    size_t readAt(uint64_t offset, void* destination, size_t length) const override {
        const uint64_t total = size();
        if (offset >= total) return 0;
        length = static_cast<size_t>(std::min<uint64_t>(length, total - offset));
        auto* out = static_cast<uint8_t*>(destination);
        size_t done = 0;
        if (offset < entry_.preloadBytes) {
            const size_t count = static_cast<size_t>(std::min<uint64_t>(length, entry_.preloadBytes - offset));
            std::memcpy(out, pack_->preloadBytes(entry_) + offset, count);
            done = count;
        }
        if (done < length) {
            const g64fs::IoFile* chunk = pack_->dataFile(entry_);
            if (!chunk) return done;
            const uint64_t inData = offset + done - entry_.preloadBytes;
            done += chunk->readAt(pack_->dataOffset(entry_) + inData, out + done, length - done);
        }
        return done;
    }

private:
    std::shared_ptr<g64fs::VpkArchive> pack_;
    g64fs::VpkEntry entry_;
};

class LooseFileSource final : public ByteSource {
public:
    explicit LooseFileSource(g64fs::IoFile file) : file_(std::move(file)) {}
    uint64_t size() const override { return file_.size(); }
    size_t readAt(uint64_t offset, void* destination, size_t length) const override { return file_.readAt(offset, destination, length); }

private:
    g64fs::IoFile file_;
};

class SearchPathOpener final : public FileOpener {
public:
    explicit SearchPathOpener(const g64fs::SearchPaths& paths) : paths_(paths) {}

    std::unique_ptr<ByteSource> open(std::string_view name) const override {
        std::string relative;
        g64fs::normalizeRelativeName(name, relative);
        const std::string lower = g64fs::toLowerAscii(relative);
        const auto set = paths_.snapshot();
        for (const g64fs::SearchPathPtr& entry : set->paths) {
            if (entry->isPack()) {
                if (const g64fs::VpkEntry* found = entry->pack->find(lower)) return std::make_unique<PackFileSource>(entry->pack, *found);
                continue;
            }
            g64fs::IoFile file;
            if (file.open(g64fs::toOsSeparators(g64fs::joinRelative(entry->root, relative)).c_str()))
                return std::make_unique<LooseFileSource>(std::move(file));
        }
        return nullptr;
    }

private:
    const g64fs::SearchPaths& paths_;
};

}   // namespace g64tex
