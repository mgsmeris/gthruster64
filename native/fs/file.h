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
    // SetBufferSize of the game: zero bytes turns buffering off, any other size turns it on. It shows only on a file being
    // written (FileWriter).
    virtual void setBuffered(bool) {}

    const std::string& name() const { return name_; }

protected:
    explicit FileObject(std::string name) : name_(std::move(name)) {}

private:
    std::string name_;
};

// What other programs, and other handles of the game, may do with a loose file while it is open for reading. The stock DLL
// opens the mode "rb" itself, for readers only, and falls back to the CRT's fopen when that is refused; every other mode goes
// to fopen at once, which lets others read and write. Neither lets anybody delete or rename the file.
enum class ReadSharing {
    ReadersFirst,   // "rb": readers only; where somebody is writing the file, writers too
    Writers         // any other mode: readers and writers
};

// A loose text file is read with CRLF turned into LF and ends at a Ctrl-Z, as the CRT does for the "rt" and "r" modes.
class FileReader final : public FileObject {
public:
    static std::unique_ptr<FileReader> openLoose(const std::string& osPath, std::string name, bool text, ReadSharing sharing);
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

// A file being written. The stock DLL writes through a stream of the CRT (fopen, then setvbuf with 32 KiB), and what the
// game and other programs can see of that stream is kept:
//   - Others may read and write the file meanwhile, and nobody may delete or rename it (the CRT's _SH_DENYNO).
//   - Written bytes collect in the buffer and reach the file when it is full, on Flush, on Seek and on Close; until then a
//     second handle does not see them. write() takes the steps of the CRT's fwrite, so that after the same calls the same
//     bytes are in the file: a full buffer goes out only when the next byte arrives, and whole multiples of the buffer size
//     go to the file directly once the buffer is empty.
//   - A file opened to append gets every block at the end it has at that moment, wherever Seek left the position. Its
//     position is 0 until the first block or byte went out, which Tell shows.
//   - A text file gets CRLF for every LF, as for the "wt" and "w" modes, when a block goes to the file: the buffer holds
//     the bytes as they were given, and Tell counts two bytes for each LF in it.
//   - Size is the size the file had when it was opened, after truncating: the stock handle keeps that number and never
//     updates it, and EndOfFile compares Tell with it.
//   - A file that is still open when the process ends, or when the DLL is unloaded, gets the bytes its buffer holds: the CRT
//     flushes every open stream then (the stock DLL at 96694).
class FileWriter final : public FileObject {
public:
    static std::unique_ptr<FileWriter> open(const std::string& osPath, std::string name, WriteMode mode, bool text);
    ~FileWriter() override;

    int read(void*, int) override { return 0; }
    int write(const void* source, int size) override;
    char* readLine(char*, int) override { return nullptr; }
    void seek(int position, SeekOrigin origin) override;
    uint32_t tell() override { return static_cast<uint32_t>(streamPosition()); }
    uint32_t size() override { return sizeAtOpen_; }
    bool atEnd() override { return tell() >= size(); }
    // Hands the buffered bytes to the system with WriteFile, which is all a stdio fflush does. FlushFileBuffers would
    // wait for the disk instead.
    void flush() override { flushBuffer(); }
    void setBuffered(bool buffered) override;

private:
    static constexpr size_t kBufferSize = 0x8000;    // the stock DLL's setvbuf for every file it opens to write
    static constexpr size_t kWriteChunk = 0x40000;   // the stock DLL hands fwrite at most this much at a time

    FileWriter(std::string name, std::unique_ptr<HeldFiles::Change> change, HANDLE handle, WriteMode mode, bool text, uint32_t sizeAtOpen)
        : FileObject(std::move(name)), change_(std::move(change)), handle_(handle), append_(mode == WriteMode::Append), text_(text),
          sizeAtOpen_(sizeAtOpen), buffer_(new uint8_t[kBufferSize]) {}

    size_t writeChunk(const uint8_t* bytes, size_t length);
    bool writeThrough(const uint8_t* bytes, size_t length);
    bool flushBuffer();
    bool flushAndPut(uint8_t byte);
    uint64_t streamPosition();

    // The files that are open for writing, and the flush of their buffers when the process ends or the DLL is unloaded.
    struct OpenWriters;
    static OpenWriters& openWriters();
    static void flushOpenWriters();

    std::unique_ptr<HeldFiles::Change> change_;   // ends after the file was closed
    HANDLE handle_;
    bool append_;
    bool text_;
    uint32_t sizeAtOpen_;
    bool buffered_ = true;
    std::unique_ptr<uint8_t[]> buffer_;
    size_t held_ = 0;   // bytes of buffer_ the file does not have yet
    // The room the CRT counts in the buffer (_cnt): none until the first byte went in, and none again after every flush,
    // which is why a full block written right after a flush goes to the file directly.
    size_t room_ = 0;
};

}   // namespace g64fs
