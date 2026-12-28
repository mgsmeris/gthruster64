// Open files: what a FileHandle_t points at. A file is read from a loose file or from a pack entry
// (preload bytes in memory, the rest from a chunk file), or written to a loose file. Like a stdio
// stream, one file object belongs to one thread at a time.
#pragma once
#include "abi.h"
#include "held_files.h"
#include "io.h"
#include "pack.h"

#include <cstdint>
#include <memory>
#include <string>

namespace g64fs {

class FileObject {
public:
    virtual ~FileObject() = default;

    virtual int read(void* destination, int size) = 0;
    virtual int write(const void* source, int size) = 0;
    // Like fgets: stops after a newline or when capacity - 1 characters were read. Null at the end of the file.
    virtual char* readLine(char* destination, int capacity) = 0;
    virtual void seek(int position, SeekOrigin origin) = 0;
    virtual uint32_t tell() = 0;
    virtual uint32_t size() = 0;
    virtual bool atEnd() = 0;
    virtual void flush() = 0;

    const std::string& name() const { return name_; }

protected:
    explicit FileObject(std::string name) : name_(std::move(name)) {}

private:
    std::string name_;
};

// A loose text file is read with CRLF turned into LF and ends at a Ctrl-Z, as the CRT does for the "rt" and "r" modes.
class FileReader final : public FileObject {
public:
    static std::unique_ptr<FileReader> openLoose(const std::string& osPath, std::string name, bool text);
    // A loose file whose content was read ahead.
    static std::unique_ptr<FileReader> openHeld(std::shared_ptr<const FileContent> content, std::string name, bool text);
    static std::unique_ptr<FileReader> openPackEntry(std::shared_ptr<const Pack> pack, PackEntryId entry, std::string name, bool text);

    int read(void* destination, int size) override;
    int write(const void*, int) override { return 0; }
    char* readLine(char* destination, int capacity) override;
    void seek(int position, SeekOrigin origin) override;
    uint32_t tell() override { return static_cast<uint32_t>(position_); }
    uint32_t size() override { return static_cast<uint32_t>(size_); }
    bool atEnd() override { return position_ >= size_; }
    void flush() override {}

private:
    static constexpr size_t kBlockSize = 16 * 1024;   // reads below this go through one block of read-ahead
    static constexpr uint8_t kCtrlZ = 0x1A;
    static constexpr size_t kTextChunk = 4096;   // raw bytes translated at a time in text mode

    FileReader(std::string name, bool text) : FileObject(std::move(name)), text_(text) {}

    size_t readRaw(void* destination, size_t length);
    size_t readData(uint64_t dataPosition, void* destination, size_t length);
    int readByte();

    bool text_;
    bool clampSeekToSize_ = false;           // a seek past the end of a map pack file stops at the end
    bool dropCarriageReturns_ = false;       // ReadLine in text mode skips every CR of a map pack file, though Read keeps them
    IoFile ownedFile_;                       // loose files
    std::shared_ptr<const Pack> pack_;   // keeps the pack alive for pack entries
    std::shared_ptr<const void> entryMemory_;   // owns the preload bytes when they are not in the pack itself
    const IoFile* file_ = nullptr;           // where the bytes after the preload come from
    uint64_t fileBase_ = 0;                  // position of the first of those bytes in file_
    const uint8_t* preload_ = nullptr;
    uint32_t preloadLength_ = 0;
    uint64_t size_ = 0;
    uint64_t position_ = 0;
    std::unique_ptr<uint8_t[]> block_;
    uint64_t blockStart_ = 0;                // data position of block_[0]
    size_t blockLength_ = 0;
};

enum class WriteMode { Truncate, Append };

// A text file is written with LF turned into CRLF, as the CRT does for the "wt" and "w" modes.
class FileWriter final : public FileObject {
public:
    static std::unique_ptr<FileWriter> open(const std::string& osPath, std::string name, WriteMode mode, bool text);
    ~FileWriter() override;

    int read(void*, int) override { return 0; }
    int write(const void* source, int size) override;
    char* readLine(char*, int) override { return nullptr; }
    void seek(int position, SeekOrigin origin) override;
    uint32_t tell() override;
    uint32_t size() override;
    bool atEnd() override { return tell() >= size(); }
    // Every write already went to the system with WriteFile, which is all a stdio fflush does. FlushFileBuffers
    // would wait for the disk instead.
    void flush() override {}

private:
    FileWriter(std::string name, std::unique_ptr<HeldFiles::Change> change, HANDLE handle, bool text)
        : FileObject(std::move(name)), change_(std::move(change)), handle_(handle), text_(text) {}

    std::unique_ptr<HeldFiles::Change> change_;   // ends after the file was closed
    HANDLE handle_;
    bool text_;
};

}   // namespace g64fs
