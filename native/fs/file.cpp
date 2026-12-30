#include "file.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace g64fs {

std::unique_ptr<FileReader> FileReader::openLoose(const std::string& osPath, std::string name, bool text, ReadSharing sharing) {
    std::unique_ptr<FileReader> reader(new FileReader(std::move(name), text));
    IoFile& file = reader->ownedFile_;
    const bool readersOnly = sharing == ReadSharing::ReadersFirst && file.open(osPath.c_str(), FILE_SHARE_READ);
    if (!readersOnly && !file.open(osPath.c_str(), FILE_SHARE_READ | FILE_SHARE_WRITE)) return nullptr;
    reader->file_ = &reader->ownedFile_;
    reader->size_ = reader->ownedFile_.size();
    return reader;
}

std::unique_ptr<FileReader> FileReader::openHeld(std::shared_ptr<const FileContent> content, std::string name, bool text) {
    std::unique_ptr<FileReader> reader(new FileReader(std::move(name), text));
    reader->preload_ = content->data();
    reader->preloadLength_ = static_cast<uint32_t>(content->size());
    reader->size_ = content->size();
    reader->entryMemory_ = std::move(content);
    return reader;
}

std::unique_ptr<FileReader> FileReader::openPackEntry(std::shared_ptr<const Pack> pack, PackEntryId entry, std::string name, bool text) {
    // The stock DLL reads the entries of a map pack as they are, also in text mode; only ReadLine folds line ends there.
    std::unique_ptr<FileReader> reader(new FileReader(std::move(name), text && pack->kind() != PackKind::MapPack));
    PackSource source;
    if (!pack->openEntry(entry, source)) return nullptr;
    reader->file_ = source.file;
    reader->fileBase_ = source.fileOffset;
    reader->preload_ = source.preload;
    reader->preloadLength_ = source.preloadLength;
    reader->size_ = source.size;
    reader->entryMemory_ = std::move(source.keepAlive);
    reader->clampSeekToSize_ = pack->kind() == PackKind::MapPack;
    reader->dropCarriageReturns_ = text && pack->kind() == PackKind::MapPack;
    reader->pack_ = std::move(pack);
    return reader;
}

size_t FileReader::readData(uint64_t dataPosition, void* destination, size_t length) {
    const uint64_t dataSize = size_ - preloadLength_;
    if (dataPosition >= dataSize) return 0;
    length = static_cast<size_t>(std::min<uint64_t>(length, dataSize - dataPosition));
    if (length >= kBlockSize) return file_->readAt(fileBase_ + dataPosition, destination, length);

    const bool inBlock = dataPosition >= blockStart_ && dataPosition < blockStart_ + blockLength_;
    if (!inBlock) {
        if (!block_) block_ = std::make_unique<uint8_t[]>(kBlockSize);
        blockStart_ = dataPosition;
        blockLength_ = file_->readAt(fileBase_ + dataPosition, block_.get(), static_cast<size_t>(std::min<uint64_t>(kBlockSize, dataSize - dataPosition)));
    }
    const size_t inBlockOffset = static_cast<size_t>(dataPosition - blockStart_);
    const size_t copied = std::min(length, blockLength_ - inBlockOffset);
    std::memcpy(destination, block_.get() + inBlockOffset, copied);
    return copied;
}

size_t FileReader::readRaw(void* destination, size_t length) {
    auto* bytes = static_cast<uint8_t*>(destination);
    size_t done = 0;
    while (done < length && position_ < size_) {
        const size_t wanted = length - done;
        size_t got;
        if (position_ < preloadLength_) {
            got = std::min<size_t>(wanted, preloadLength_ - position_);
            std::memcpy(bytes + done, preload_ + position_, got);
        } else {
            got = readData(position_ - preloadLength_, bytes + done, wanted);
        }
        if (got == 0) break;
        done += got;
        position_ += got;
    }
    return done;
}

int FileReader::read(void* destination, int size) {
    if (size <= 0) return 0;
    if (!text_) return static_cast<int>(readRaw(destination, static_cast<size_t>(size)));

    // Translate through a scratch block so that bytes of the caller's buffer past the result are left alone.
    auto* out = static_cast<uint8_t*>(destination);
    uint8_t scratch[kTextChunk];
    size_t produced = 0;
    while (produced < static_cast<size_t>(size)) {
        const size_t rawRead = readRaw(scratch, std::min<size_t>(sizeof scratch, static_cast<size_t>(size) - produced));
        if (rawRead == 0) break;
        // Drop the CR of every CRLF; a CR that ends the chunk is decided by the next byte of the file.
        for (size_t i = 0; i < rawRead; ++i) {
            const uint8_t c = scratch[i];
            if (c == kCtrlZ && !pack_) {
                // The CRT ends a text file at Ctrl-Z; the read position stays on it.
                position_ -= rawRead - i;
                return static_cast<int>(produced);
            }
            if (c == '\r') {
                uint8_t next = 0;
                if (i + 1 < rawRead) {
                    next = scratch[i + 1];
                } else if (readRaw(&next, 1) == 1) {
                    --position_;   // only looked at it
                }
                if (next == '\n') continue;
            }
            out[produced++] = c;
        }
    }
    return static_cast<int>(produced);
}

int FileReader::readByte() {
    uint8_t value;
    return read(&value, 1) == 1 ? value : -1;
}

char* FileReader::readLine(char* destination, int capacity) {
    if (capacity <= 1) return nullptr;
    int count = 0;
    while (count < capacity - 1) {
        // The stock ReadLine takes the bytes of a pack entry as they are (a map pack's CRs are dropped below); a loose file
        // goes through the text translation of Read.
        int c;
        if (pack_) {
            uint8_t raw;
            c = readRaw(&raw, 1) == 1 ? raw : -1;
        } else {
            c = readByte();
        }
        if (c < 0) break;
        if (c == '\r' && dropCarriageReturns_) continue;
        // The stock DLL ends the line at a NUL byte and returns it as a newline.
        if (c == 0) c = '\n';
        destination[count++] = static_cast<char>(c);
        if (c == '\n') break;
    }
    if (count == 0) return nullptr;
    destination[count] = '\0';
    return destination;
}

void FileReader::seek(int position, SeekOrigin origin) {
    int64_t target = position;
    if (origin == SeekOrigin::Current) target += static_cast<int64_t>(position_);
    else if (origin == SeekOrigin::Tail) target += static_cast<int64_t>(size_);
    if (clampSeekToSize_) target = std::min<int64_t>(target, static_cast<int64_t>(size_));
    if (target >= 0) position_ = static_cast<uint64_t>(target);
}

struct FileWriter::OpenWriters {
    std::mutex mutex;
    std::unordered_set<FileWriter*> files;
};

FileWriter::OpenWriters& FileWriter::openWriters() {
    // Never destroyed: a file can be closed for as long as the process lives. The first file sets up the flush, which the
    // CRT runs when the process ends through exit and when the DLL is unloaded.
    static OpenWriters* const writers = [] {
        std::atexit(&FileWriter::flushOpenWriters);
        return new OpenWriters;
    }();
    return *writers;
}

void FileWriter::flushOpenWriters() {
    OpenWriters& writers = openWriters();
    // When the process ends, its other threads are gone already, and one of them may have held the lock while it opened
    // or closed a file: the list cannot be read then.
    const std::unique_lock<std::mutex> lock(writers.mutex, std::try_to_lock);
    if (!lock) return;
    for (FileWriter* const file : writers.files) file->flushBuffer();
}

std::unique_ptr<FileWriter> FileWriter::open(const std::string& osPath, std::string name, WriteMode mode, bool text) {
    const DWORD disposition = mode == WriteMode::Truncate ? CREATE_ALWAYS : OPEN_ALWAYS;
    auto change = std::make_unique<HeldFiles::Change>(osPath);   // opening to truncate changes the file already
    const HANDLE handle = CreateFileA(osPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disposition, FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER fileSize = {};
    GetFileSizeEx(handle, &fileSize);
    std::unique_ptr<FileWriter> file(
        new FileWriter(std::move(name), std::move(change), handle, mode, text, static_cast<uint32_t>(fileSize.QuadPart)));
    OpenWriters& writers = openWriters();
    const std::lock_guard<std::mutex> lock(writers.mutex);
    writers.files.insert(file.get());
    return file;
}

FileWriter::~FileWriter() {
    {
        OpenWriters& writers = openWriters();
        const std::lock_guard<std::mutex> lock(writers.mutex);
        writers.files.erase(this);
    }
    flushBuffer();
    CloseHandle(handle_);
}

// The CRT's fwrite returns the bytes it took before a write to the file failed, and the stock DLL goes on with the next
// chunk after a failure; so does this.
int FileWriter::write(const void* source, int size) {
    if (size <= 0) return 0;
    const auto* bytes = static_cast<const uint8_t*>(source);
    const size_t length = static_cast<size_t>(size);
    size_t taken = 0;
    for (size_t at = 0; at < length; at += kWriteChunk) taken += writeChunk(bytes + at, std::min(length - at, kWriteChunk));
    return static_cast<int>(taken);
}

// One call of the CRT's fwrite.
size_t FileWriter::writeChunk(const uint8_t* bytes, size_t length) {
    if (!buffered_) return writeThrough(bytes, length) ? length : 0;
    size_t remaining = length;
    while (remaining != 0) {
        if (room_ != 0) {
            const size_t copied = std::min(remaining, room_);
            std::memcpy(buffer_.get() + held_, bytes, copied);
            held_ += copied;
            room_ -= copied;
            bytes += copied;
            remaining -= copied;
        } else if (remaining >= kBufferSize) {
            const size_t whole = remaining - remaining % kBufferSize;
            if (!flushBuffer() || !writeThrough(bytes, whole)) break;
            bytes += whole;
            remaining -= whole;
        } else {
            if (!flushAndPut(*bytes)) break;
            ++bytes;
            --remaining;
        }
    }
    return length - remaining;
}

// The CRT's _write: at the end of a file opened to append, with CRLF for every LF of a text file.
bool FileWriter::writeThrough(const uint8_t* bytes, size_t length) {
    if (append_) SetFilePointerEx(handle_, LARGE_INTEGER{}, nullptr, FILE_END);
    std::vector<uint8_t> translated;
    if (text_ && std::memchr(bytes, '\n', length)) {
        translated.reserve(length + length / 8);
        for (size_t i = 0; i < length; ++i) {
            if (bytes[i] == '\n') translated.push_back('\r');
            translated.push_back(bytes[i]);
        }
        bytes = translated.data();
        length = translated.size();
    }
    DWORD written = 0;
    return WriteFile(handle_, bytes, static_cast<DWORD>(length), &written, nullptr) && written == length;
}

// The CRT's fflush: the buffered bytes go to the file, and the buffer counts as having no room until the next byte arrives.
bool FileWriter::flushBuffer() {
    const size_t pending = held_;
    held_ = 0;
    room_ = 0;
    return pending == 0 || writeThrough(buffer_.get(), pending);
}

// The CRT's _flsbuf: the buffered bytes go to the file and `byte` starts the buffer anew. With nothing buffered, a file opened
// to append has its position moved to the end here already.
bool FileWriter::flushAndPut(uint8_t byte) {
    const size_t pending = held_;
    held_ = 1;
    room_ = kBufferSize - 1;
    bool written = true;
    if (pending != 0) written = writeThrough(buffer_.get(), pending);
    else if (append_) SetFilePointerEx(handle_, LARGE_INTEGER{}, nullptr, FILE_END);
    buffer_[0] = byte;
    return written;
}

// The CRT's setvbuf, as the stock DLL calls it: what is buffered goes to the file first.
void FileWriter::setBuffered(bool buffered) {
    flushBuffer();
    buffered_ = buffered;
}

// The CRT's fseek: a move from the current position counts from what Tell says, then the buffer goes to the file.
void FileWriter::seek(int position, SeekOrigin origin) {
    LARGE_INTEGER target;
    target.QuadPart = position;
    if (origin == SeekOrigin::Current) target.QuadPart += static_cast<int64_t>(streamPosition());
    flushBuffer();
    SetFilePointerEx(handle_, target, nullptr, origin == SeekOrigin::Tail ? FILE_END : FILE_BEGIN);
}

// The CRT's ftell: where the file is, plus what the buffer will add to it.
uint64_t FileWriter::streamPosition() {
    LARGE_INTEGER filePosition = {};
    SetFilePointerEx(handle_, LARGE_INTEGER{}, &filePosition, FILE_CURRENT);
    uint64_t ahead = held_;
    if (text_) ahead += static_cast<uint64_t>(std::count(buffer_.get(), buffer_.get() + held_, uint8_t{'\n'}));
    return static_cast<uint64_t>(filePosition.QuadPart) + ahead;
}

}   // namespace g64fs
