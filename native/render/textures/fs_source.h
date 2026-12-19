// Reads files through the search paths of fs/ (loose directories and VPK packs) as ByteSources, so
// the texture code can read a VTF's byte ranges straight out of a pack without copying the file.
#pragma once
#include "byte_source.h"
#include "../../fs/path.h"
#include "../../fs/search_paths.h"

namespace g64tex {

// A file inside a pack (VPK, GMA or a map's zip): the bytes in memory first, then the rest in the pack's file.
class PackFileSource final : public ByteSource {
public:
    PackFileSource(std::shared_ptr<g64fs::Pack> pack, g64fs::PackSource source) : pack_(std::move(pack)), source_(std::move(source)) {}

    uint64_t size() const override { return source_.size; }

    size_t readAt(uint64_t offset, void* destination, size_t length) const override {
        if (offset >= source_.size) return 0;
        length = static_cast<size_t>(std::min<uint64_t>(length, source_.size - offset));
        auto* out = static_cast<uint8_t*>(destination);
        size_t done = 0;
        if (offset < source_.preloadLength) {
            const size_t count = static_cast<size_t>(std::min<uint64_t>(length, source_.preloadLength - offset));
            std::memcpy(out, source_.preload + offset, count);
            done = count;
        }
        if (done < length) {
            if (!source_.file) return done;
            const uint64_t inFile = offset + done - source_.preloadLength;
            done += source_.file->readAt(source_.fileOffset + inFile, out + done, length - done);
        }
        return done;
    }

private:
    std::shared_ptr<g64fs::Pack> pack_;   // keeps the pack's files open
    g64fs::PackSource source_;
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
                const g64fs::PackEntryId found = entry->pack->find(lower);
                if (found == g64fs::kNoPackEntry) continue;
                g64fs::PackSource source;
                if (!entry->pack->openEntry(found, source)) return nullptr;
                return std::make_unique<PackFileSource>(entry->pack, std::move(source));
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
