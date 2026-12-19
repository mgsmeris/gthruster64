// The stdio layer of the main interface (slots 125-143: FS_fopen ... FS_SectorSize): thin wrappers over the C runtime.
// The handle is the runtime's FILE*; nothing outside the DLL reads it, because no module calls these slots (the survey in
// docs/fs-rewrite.md) and the stock DLL's own handle type is private to it.
#pragma once
#include <cstdarg>
#include <cstddef>
#include <cstdint>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace g64fs::stdio {

void* open(const char* path, const char* mode, unsigned flags, int64_t* size);
void setBufferSize(void* file, unsigned bytes);
void close(void* file);
int seek(void* file, int64_t position, int origin);
int64_t tell(void* file);
int atEnd(void* file);
size_t read(void* destination, size_t destinationSize, size_t size, void* file);
size_t write(const void* source, size_t size, void* file);
bool setMode(void* file, int mode);
int formatted(void* file, const char* format, va_list arguments);
int error(void* file);
int flush(void* file);
char* readLine(char* destination, int capacity, void* file);
int status(const char* path, void* result);
int changeMode(const char* path, int mode);
void* findFirst(const char* pattern, WIN32_FIND_DATAA* data);
bool findNext(void* handle, WIN32_FIND_DATAA* data);
bool findClose(void* handle);
size_t sectorSize(void* file);

}   // namespace g64fs::stdio
