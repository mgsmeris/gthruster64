#include "stdio_layer.h"

#include "held_files.h"

#include <io.h>
#include <stdio.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstring>

namespace g64fs::stdio {
namespace {

constexpr size_t kDefaultSectorSize = 512;

FILE* asFile(void* handle) { return static_cast<FILE*>(handle); }

}   // namespace

void* open(const char* path, const char* mode, unsigned /*flags*/, int64_t* size) {
    if (!path || !mode) return nullptr;
    if (std::strpbrk(mode, "wa+")) HeldFiles::instance().dropAll();
    FILE* const file = std::fopen(path, mode);
    if (file && size) {
        const int64_t start = _ftelli64(file);
        _fseeki64(file, 0, SEEK_END);
        *size = _ftelli64(file);
        _fseeki64(file, start, SEEK_SET);
    }
    return file;
}

void setBufferSize(void* file, unsigned bytes) {
    if (file) std::setvbuf(asFile(file), nullptr, bytes ? _IOFBF : _IONBF, bytes);
}

void close(void* file) {
    if (file) std::fclose(asFile(file));
}

int seek(void* file, int64_t position, int origin) { return file ? _fseeki64(asFile(file), position, origin) : -1; }
int64_t tell(void* file) { return file ? _ftelli64(asFile(file)) : -1; }
int atEnd(void* file) { return file ? std::feof(asFile(file)) : 1; }

size_t read(void* destination, size_t destinationSize, size_t size, void* file) {
    if (!file || !destination) return 0;
    return fread_s(destination, destinationSize, 1, size, asFile(file));
}

size_t write(const void* source, size_t size, void* file) {
    return file && source ? std::fwrite(source, 1, size, asFile(file)) : 0;
}

bool setMode(void* file, int mode) { return file && _setmode(_fileno(asFile(file)), mode) != -1; }

int formatted(void* file, const char* format, va_list arguments) {
    return file && format ? std::vfprintf(asFile(file), format, arguments) : -1;
}

int error(void* file) { return file ? std::ferror(asFile(file)) : 1; }
int flush(void* file) { return file ? std::fflush(asFile(file)) : -1; }

char* readLine(char* destination, int capacity, void* file) {
    return file && destination && capacity > 0 ? std::fgets(destination, capacity, asFile(file)) : nullptr;
}

int status(const char* path, void* result) {
    return path && result ? _stat64(path, static_cast<struct _stat64*>(result)) : -1;
}

int changeMode(const char* path, int mode) { return path ? _chmod(path, mode) : -1; }

void* findFirst(const char* pattern, WIN32_FIND_DATAA* data) {
    if (!pattern || !data) return INVALID_HANDLE_VALUE;
    return FindFirstFileA(pattern, data);
}

bool findNext(void* handle, WIN32_FIND_DATAA* data) { return data && FindNextFileA(handle, data) != FALSE; }
bool findClose(void* handle) { return FindClose(handle) != FALSE; }

size_t sectorSize(void*) { return kDefaultSectorSize; }

}   // namespace g64fs::stdio
