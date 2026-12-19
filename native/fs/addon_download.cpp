// Addon::Task::DownloadFile: downloads one workshop item through Steam and turns Garry's legacy container (LZMA with a trailer) into
// cache/workshop/<id>.gma. The file is read and unpacked on worker threads; the task only polls them.
#include "addon_tasks.h"

#include "LzmaDec.h"
#include "addon_records.h"
#include "path.h"
#include "steam_ugc.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>
#include <vector>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}

namespace g64fs {
namespace {

constexpr uint32_t kGarrysModAppId = 4000;
constexpr int kDownloadItemResultCallbackId = 3406;
constexpr uint32_t kLegacyTrailerMagic = 0xBEEFCACE;   // the last four bytes of a legacy container
constexpr size_t kLegacyTrailerSize = 8;               // uncompressed size, then the magic
constexpr size_t kGmaTimestampOffset = 13;             // "GMAD", version, owner id (8): the time stamp field
constexpr size_t kLzmaHeaderSize = LZMA_PROPS_SIZE + 8;
constexpr size_t kExtractChunk = 1 << 20;
constexpr uint64_t kMaxExtractedSize = UINT32_MAX;     // GmaArchive::mount refuses a pack above 4 GB
constexpr int kStalledBytesPerWindow = 0x2000;
constexpr int kStalledWindowsBeforeCancel = 5;
constexpr auto kStallWindow = std::chrono::seconds(10);
constexpr uint32_t kInstallPathCapacity = 0x400;
constexpr int kGameBeforeProgressSlot = 19;

uint32_t readLittleEndian32(const uint8_t* at) {
    uint32_t value;
    std::memcpy(&value, at, sizeof value);
    return value;
}

void* allocate(void*, size_t size) { return std::malloc(size); }
void release(void*, void* block) { std::free(block); }

// Reads the installed container of a workshop item on its own thread (stock class: the "threaded UGC access" job).
class ReadInstalledFile {
public:
    explicit ReadInstalledFile(PublishedFileId id) : id_(id), thread_([this] { run(); }) {}
    ~ReadInstalledFile() { thread_.join(); }

    bool finished() const { return finished_; }
    bool loaded() const { return loaded_; }
    std::vector<uint8_t>& data() { return data_; }

private:
    void run() {
        char path[kInstallPathCapacity] = {};
        uint64_t size = 0;
        uint32_t timestamp = 0;
        if (!SteamUgc::instance().itemInstallInfo(id_, size, path, sizeof(path), timestamp)) {
            Warning("Threaded UGC Access failed for %llu (GetItemInstallInfo)\n", static_cast<unsigned long long>(id_));
            finished_ = true;
            return;
        }
        const HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER fileSize{};
        if (file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &fileSize)) {
            data_.resize(static_cast<size_t>(fileSize.QuadPart));
            DWORD read = 0;
            loaded_ = ReadFile(file, data_.data(), static_cast<DWORD>(data_.size()), &read, nullptr) && read == data_.size();
        }
        if (file == INVALID_HANDLE_VALUE || !loaded_) Warning("Failed to read addon file %s! Does it exist?\n", path);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        finished_ = true;
    }

    PublishedFileId id_;
    std::atomic<bool> finished_{false};
    std::atomic<bool> loaded_{false};
    std::vector<uint8_t> data_;
    std::thread thread_;
};

// Unpacks the LZMA stream (5 property bytes, the 64-bit size, the data) of a legacy container into a file.
class ExtractToFile {
public:
    ExtractToFile(std::vector<uint8_t> packed, std::string outputPath)
        : packed_(std::move(packed)), outputPath_(std::move(outputPath)), thread_([this] { run(); }) {}
    ~ExtractToFile() { thread_.join(); }

    bool finished() const { return finished_; }
    bool succeeded() const { return succeeded_; }
    float progress() const { return totalSize_ == 0 ? 0.0f : static_cast<float>(written_) / static_cast<float>(totalSize_); }

private:
    void run() {
        succeeded_ = decode();
        finished_ = true;
    }

    bool decode() {
        if (packed_.size() < kLzmaHeaderSize) return false;
        uint64_t totalSize;
        std::memcpy(&totalSize, packed_.data() + LZMA_PROPS_SIZE, sizeof totalSize);
        // The size comes from the download; a pack the addon layer would refuse to mount is not written to disk.
        if (totalSize > kMaxExtractedSize) return false;
        totalSize_ = totalSize;

        std::error_code error;
        std::filesystem::create_directories(std::filesystem::path(outputPath_).parent_path(), error);
        FILE* const output = std::fopen(outputPath_.c_str(), "wb");
        if (!output) return false;

        ISzAlloc allocator = {&allocate, &release};
        CLzmaDec decoder;
        LzmaDec_Construct(&decoder);
        bool ok = LzmaDec_Allocate(&decoder, packed_.data(), LZMA_PROPS_SIZE, &allocator) == SZ_OK;
        if (ok) {
            LzmaDec_Init(&decoder);
            std::vector<uint8_t> chunk(kExtractChunk);
            const uint8_t* input = packed_.data() + kLzmaHeaderSize;
            size_t inputLeft = packed_.size() - kLzmaHeaderSize;
            while (ok && written_ < totalSize_) {
                const SizeT wanted = static_cast<SizeT>(std::min<uint64_t>(chunk.size(), totalSize_ - written_));
                SizeT produced = wanted;
                SizeT consumed = static_cast<SizeT>(inputLeft);
                ELzmaStatus status;
                ok = LzmaDec_DecodeToBuf(&decoder, chunk.data(), &produced, input, &consumed, LZMA_FINISH_ANY, &status) == SZ_OK &&
                     std::fwrite(chunk.data(), 1, produced, output) == produced && (produced != 0 || consumed != 0);
                input += consumed;
                inputLeft -= consumed;
                written_ += produced;
            }
            LzmaDec_Free(&decoder, &allocator);
        }
        ok = std::fclose(output) == 0 && ok && written_ == totalSize_;
        return ok;
    }

    std::vector<uint8_t> packed_;
    std::string outputPath_;
    std::atomic<uint64_t> totalSize_{0};   // set by the worker, read by progress()
    std::atomic<uint64_t> written_{0};
    std::atomic<bool> finished_{false};
    std::atomic<bool> succeeded_{false};
    std::thread thread_;
};

// The result struct of DownloadItemResult_t.
struct DownloadItemResult {
    uint32_t appId;
    uint64_t publishedFileId;
    int32_t result;
};

class DownloadFile final : public Job {
public:
    explicit DownloadFile(const SubscriptionRecord& record) : record_(record), downloaded_(this) {}
    ~DownloadFile() override {
        if (downloaded_.flags & 1) steamApiExports()->unregisterCallback(&downloaded_);
    }

    void start() override {
        SteamUgc& ugc = SteamUgc::instance();
        constexpr uint32_t kLegacyAndInstalled = ugc_item_state::LegacyItem | ugc_item_state::Installed;
        if ((ugc.itemState(record_.workshopId) & kLegacyAndInstalled) == kLegacyAndInstalled && !record_.flagB4) {
            beginExtraction();
            if (workshop::Notifier notifier(addon_); notifier)
                notifier.itemDownloadStarted(record_.workshopId, record_.fieldA8, record_.name.c_str(), static_cast<int>(record_.fieldA0));
            return;
        }
        callVirtual<void>(addon_, addon_slot::Unmount, record_.workshopId, "for update");
        if (!ugc.downloadItem(record_.workshopId, true)) {
            Warning("Workshop: Failed to start Workshop Item download for '%s' (%llu)!\n", record_.name.c_str(), static_cast<unsigned long long>(record_.workshopId));
            fail("Failed to start addon download");
            return;
        }
        if (downloaded_.flags & 1) steamApiExports()->unregisterCallback(&downloaded_);
        steamApiExports()->registerCallback(&downloaded_, kDownloadItemResultCallbackId);
        if (workshop::Notifier notifier(addon_); notifier)
            notifier.itemDownloadStarted(record_.workshopId, record_.fieldA8, record_.name.c_str(), static_cast<int>(record_.fieldA0));
        windowStart_ = std::chrono::steady_clock::now();
        windowBytes_ = 0;
    }

    void update() override {
        // Without an interface to report to, the stock task does not advance at all.
        if (!workshop::Notifier(addon_)) return;
        if (reader_) {
            pollReader();
        } else if (extractor_) {
            pollExtractor();
        } else {
            pollDownload();
        }
    }

    bool isDone() override { return done_; }

private:
    // CCallback of DownloadItemResult_t.
    class ItemDownloaded final : public CallbackBase {
    public:
        explicit ItemDownloaded(DownloadFile* owner) : owner_(owner) {}
        void Run(void* parameter) override { owner_->onItemDownloaded(*static_cast<const DownloadItemResult*>(parameter)); }
        void Run(void* parameter, bool, SteamApiCall) override { Run(parameter); }
        int GetCallbackSizeBytes() override { return sizeof(DownloadItemResult); }

    private:
        DownloadFile* owner_;
    };

    void fail(const char* reason) {
        done_ = true;
        record_.flagB6 = 1;
        callVirtual<void>(addon_, addon_slot::DetailsPending, &record_);
        workshop::raiseHook("addon_download_failed", 2, (record_.name + ";" + reason).c_str());
    }

    std::string outputPath() const {
        FileSystem& fs = workshop::files();
        std::string path;
        if (void* const game = gameInterface())
            path = std::string(callVirtual<const char*>(game, game_slot::GameDirectory)) + "/" + record_.cachePath;
        else
            path = fs.writeTargetFor(record_.cachePath, "MOD");
        std::replace(path.begin(), path.end(), '\\', '/');
        return path;
    }

    // The item is installed as a legacy container: read it and unpack it.
    void beginExtraction() {
        callVirtual<void>(addon_, addon_slot::DetailsDownloaded, &record_);
        if (record_.cachePath.empty()) record_.cachePath = workshop::cachePathOf(record_.workshopId);
        outputPath_ = outputPath();
        reader_ = std::make_unique<ReadInstalledFile>(record_.workshopId);
        done_ = false;
    }

    void onItemDownloaded(const DownloadItemResult& event) {
        if (event.appId != kGarrysModAppId) {
            Warning("OnItemDownloaded: invalid app id %i?\n", static_cast<int>(event.appId));
            return;
        }
        if (event.publishedFileId != record_.workshopId) return;
        done_ = true;
        record_.flagB7 = (SteamUgc::instance().itemState(record_.workshopId) >> 1) & 1;
        if (workshop::Notifier notifier(addon_); notifier) notifier.itemDownloaded(record_.workshopId);
        callVirtual<void>(addon_, addon_slot::DetailsDownloaded, &record_);
        if (event.result != 1) {
            const std::string text = workshop::resultText(event.result);
            Warning("Error downloading file '%s' (%llu)! - %s\n", record_.name.c_str(), static_cast<unsigned long long>(record_.workshopId), text.c_str());
            fail(("Steam Error: " + text).c_str());
            return;
        }
        if (!record_.flagB7) return;
        record_.cachePath = workshop::cachePathOf(record_.workshopId);
        beginExtraction();
    }

    void pollReader() {
        if (!reader_->finished()) return;
        if (!reader_->loaded()) {
            Warning("Failed to load file for %llu!\n", static_cast<unsigned long long>(record_.workshopId));
            fail("Failed to read addon file");
            reader_.reset();
            return;
        }
        std::vector<uint8_t> packed = std::move(reader_->data());
        reader_.reset();
        if (packed.empty()) {
            Warning("This should never happen: Addon '%s' (%llu) is 0 bytes.\n", record_.name.c_str(), static_cast<unsigned long long>(record_.workshopId));
        } else if (packed.size() >= kLegacyTrailerSize && readLittleEndian32(packed.data() + packed.size() - 4) == kLegacyTrailerMagic) {
            packed.resize(packed.size() - kLegacyTrailerSize);
        } else {
            Warning("Addon '%s' (%llu) was created with a 3rd party tool, which might cause install/load issues.\n", record_.name.c_str(),
                    static_cast<unsigned long long>(record_.workshopId));
        }
        extractor_ = std::make_unique<ExtractToFile>(std::move(packed), outputPath_);
        done_ = false;
    }

    void pollExtractor() {
        if (!extractor_->finished()) {
            if (workshop::Notifier notifier(addon_); notifier)
                notifier.extractionProgress(record_.workshopId, record_.fieldA8, record_.name.c_str(), static_cast<int>(extractor_->progress() * 100.0f));
            return;
        }
        const bool extracted = extractor_->succeeded();
        extractor_.reset();
        if (!extracted) {
            Warning("Extraction failed.. Oh oh! (%s) (%llu)\n", outputPath_.c_str(), static_cast<unsigned long long>(record_.workshopId));
            fail("Failed to extract file");
            return;
        }
        if (!stampTimestamp()) Warning("This should not happen - failed to write timestamp to '%s'!\n", outputPath_.c_str());
        done_ = true;
        callVirtual<void>(addon_, addon_slot::DetailsDownloaded, &record_);
    }

    // The container's own time stamp is replaced by the item's update time, which the subscription record carries.
    bool stampTimestamp() const {
        FILE* const file = std::fopen(outputPath_.c_str(), "rb+");
        if (!file) return false;
        const uint32_t stamp = record_.size;
        const bool ok = std::fseek(file, static_cast<long>(kGmaTimestampOffset), SEEK_SET) == 0 && std::fwrite(&stamp, sizeof stamp, 1, file) == 1;
        return std::fclose(file) == 0 && ok;
    }

    // Reports the transfer and cancels a download that moved less than 8 KiB in six ten-second windows.
    void pollDownload() {
        // The stock task calls this game interface slot first; what it does is not identified, so the call is only repeated.
        if (void* const game = gameInterface()) callVirtual<void>(game, kGameBeforeProgressSlot);
        SteamUgc& ugc = SteamUgc::instance();
        uint64_t downloaded = 0, total = 0;
        if (ugc.itemDownloadInfo(record_.workshopId, downloaded, total) && total != 0) {
            if (workshop::Notifier notifier(addon_); notifier)
                notifier.transferProgress(record_.workshopId, record_.fieldA8, record_.name.c_str(), static_cast<int>(downloaded), static_cast<int>(total));
            windowBytes_ += static_cast<int>(downloaded) - lastDownloaded_;
            lastDownloaded_ = static_cast<int>(downloaded);
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - windowStart_ <= kStallWindow) return;
        bool cancelled = false;
        if (windowBytes_ < kStalledBytesPerWindow) {
            Msg("Transferred %s (%i) in 10 seconds\n", std::to_string(windowBytes_).c_str(), windowBytes_);
            if (++stalledWindows_ > kStalledWindowsBeforeCancel) {
                Warning("Cancelling workshop download %llu, it's too slow.. maybe stuck? Try again later.\n", static_cast<unsigned long long>(record_.workshopId));
                if (downloaded_.flags & 1) steamApiExports()->unregisterCallback(&downloaded_);
                fail("Download was too slow");
                cancelled = true;
            }
        } else {
            stalledWindows_ = 0;
        }
        windowBytes_ = 0;
        windowStart_ = cancelled ? now : std::chrono::steady_clock::now();
    }

    SubscriptionRecord record_;
    ItemDownloaded downloaded_;
    std::string outputPath_;
    std::unique_ptr<ReadInstalledFile> reader_;
    std::unique_ptr<ExtractToFile> extractor_;
    bool done_ = false;
    int windowBytes_ = 0;
    int lastDownloaded_ = 0;
    int stalledWindows_ = 0;
    std::chrono::steady_clock::time_point windowStart_ = std::chrono::steady_clock::now();
};

}   // namespace

namespace workshop {
std::unique_ptr<Job> makeDownloadFile(const SubscriptionRecord& record) { return std::make_unique<DownloadFile>(record); }
}   // namespace workshop

}   // namespace g64fs
