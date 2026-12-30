// The binary face of the DLL: CreateInterface, the two vtables and the slot functions that adapt the
// interface's raw pointers to FileSystem and AsyncEngine.
//
// The object has the shape of the stock one (docs/gmod-filesystem.md 1.3): two vtable pointers, the main
// table of 144 slots at +0 and the 17-slot VBaseFileSystem011 table at +8. Both interfaces are served from
// this one object, so the pointer for VBaseFileSystem011 is the object plus 8, as the engine expects.
// There is no per-object state: the file system is one process-wide instance, so the `this` of every slot
// is ignored. A null name or path ID where one is required fails the call: names come from game code and Lua.
#include "abi.h"
#include "async.h"
#include "build_search_paths.h"
#include "console.h"
#include "dir_cache.h"
#include "file_system.h"
#include "files_ahead.h"
#include "game_interface.h"
#include "../gamesdk/game_memory.h"
#include "held_files.h"
#include "key_values.h"
#include "memory_files.h"
#include "name_table.h"
#include "path.h"
#include "queued_loader.h"
#include "report.h"
#include "slots.h"
#include "stdio_layer.h"
#include "subsystems.h"
#include "../tested_builds.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdarg>
#include <ctime>
#include <iterator>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <unordered_set>
#include <utility>

namespace g64fs {
namespace {

struct InterfaceObject {
    void** mainVtable;   // +0: VFileSystem022
    void** baseVtable;   // +8: VBaseFileSystem011
};

void* g_mainVtable[kMainSlotCount];
void* g_baseVtable[kBaseSlotCount];
InterfaceObject g_object = {g_mainVtable, g_baseVtable};

struct State {
    FileSystem fileSystem;
    AsyncEngine async{fileSystem};
    FileCaches fileCaches{fileSystem.memoryFiles(), async, &g_object};
};

State& state() {
    static State* const instance = new State();   // lives until the process ends: async workers may outlive any static destructor
    return *instance;
}

FileSystem& fileSystem() { return state().fileSystem; }


FileObject* asFile(void* handle) { return static_cast<FileObject*>(handle); }

// Copies `text` into the caller's buffer, always terminated; returns false when it does not fit.
bool copyOut(const std::string& text, char* destination, int capacity) {
    if (capacity <= 0 || text.size() >= static_cast<size_t>(capacity)) return false;
    std::memcpy(destination, text.c_str(), text.size() + 1);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Slots that are not implemented yet: report the slot once and return the documented failure value.

std::atomic<bool> g_mainReported[kMainSlotCount];
std::atomic<bool> g_baseReported[kBaseSlotCount];

template <int Slot>
int64_t unimplementedMainSlot() {
    if (!g_mainReported[Slot].exchange(true))
        report("filesystem: slot %d (%s) of VFileSystem022 is not implemented in this build\n", Slot, mainSlotName(Slot));
    return mainSlotFailureValue(Slot);
}

template <int Slot>
int64_t unimplementedBaseSlot() {
    if (!g_baseReported[Slot].exchange(true))
        report("filesystem: slot %d (%s) of VBaseFileSystem011 is not implemented in this build\n", Slot, baseSlotName(Slot));
    return 0;
}

void* mainGetAddonSystem(void*) { return subsystemObject(Subsystem::Addon); }
void* mainGetGamemodeSystem(void*) { return subsystemObject(Subsystem::Gamemode); }
void* mainGetGameDepotSystem(void*) { return subsystemObject(Subsystem::GameDepot); }
void* mainGetLegacyAddons(void*) { return subsystemObject(Subsystem::LegacyAddons); }
void* mainGetLanguage(void*) { return subsystemObject(Subsystem::Language); }

template <int... Slots>
void fillUnimplementedMain(std::integer_sequence<int, Slots...>) {
    ((g_mainVtable[Slots] = reinterpret_cast<void*>(&unimplementedMainSlot<Slots>)), ...);
}

template <int... Slots>
void fillUnimplementedBase(std::integer_sequence<int, Slots...>) {
    ((g_baseVtable[Slots] = reinterpret_cast<void*>(&unimplementedBaseSlot<Slots>)), ...);
}

// ---------------------------------------------------------------------------------------------
// VBaseFileSystem011

int baseRead(void*, void* output, int size, void* file) {
    return file ? asFile(file)->read(output, size) : 0;
}

int baseWrite(void*, const void* input, int size, void* file) {
    return file ? asFile(file)->write(input, size) : 0;
}

void* baseOpen(void*, const char* name, const char* options, const char* pathId) {
    return fileSystem().open(name, options, pathId).release();
}

void baseClose(void*, void* file) { delete asFile(file); }

void baseSeek(void*, void* file, int position, int origin) {
    if (file) asFile(file)->seek(position, static_cast<SeekOrigin>(origin));
}

unsigned baseTell(void*, void* file) { return file ? asFile(file)->tell() : 0; }

unsigned baseSizeOfHandle(void*, void* file) { return file ? asFile(file)->size() : 0; }

unsigned baseSizeOfName(void*, const char* name, const char* pathId) {
    if (name) {
        if (const std::optional<int> memory = fileSystem().memoryFileLength(name, pathId)) return *memory < 0 ? 0 : static_cast<unsigned>(*memory);
    }
    Location location;
    return name && fileSystem().locateFile(name, pathId, kFilterNone, location) ? static_cast<unsigned>(location.size) : 0;
}

void baseFlush(void*, void* file) {
    if (file) asFile(file)->flush();
}

bool baseFileExists(void*, const char* name, const char* pathId) {
    if (name) {
        if (const std::optional<int> memory = fileSystem().memoryFileLength(name, pathId)) return *memory >= 0;
    }
    Location location;
    return name && fileSystem().locateFile(name, pathId, kFilterNone, location);
}

bool baseReadFile(void*, const char* name, const char* pathId, UtlBuffer* buffer, int maxBytes, int startingByte, AllocFunc alloc) {
    return fileSystem().readFileToBuffer(name, pathId, *buffer, maxBytes, startingByte, alloc);
}

bool baseWriteFile(void*, const char* name, const char* pathId, UtlBuffer* buffer) {
    return fileSystem().writeBufferToFile(name, pathId, *buffer);
}

// ---------------------------------------------------------------------------------------------
// VFileSystem022

// The engine's console is the only interface asked for (the stock Connect is tier1's ConnectTier1Libraries).
bool mainConnect(void*, void* factory) {
    Console::instance().connect(reinterpret_cast<g64sdk::CreateInterfaceFn>(factory));
    return true;
}
void mainDisconnect(void*) { Console::instance().disconnect(); }

void beginFilesAhead(const FileWant* wants, uint32_t count) { HeldFiles::instance().begin(fileSystem(), wants, count); }
bool endFilesAhead(FilesAheadStats* stats) { return HeldFiles::instance().end(*stats); }
FilesAhead g_filesAhead = {sizeof(FilesAhead), &beginFilesAhead, &endFilesAhead};

void setLookupCacheEnabled(bool enabled) { DirCache::instance().setEnabled(enabled); }
void lookupCacheStats(LookupCacheStats* stats) {
    if (stats) DirCache::instance().stats(*stats);
}
LookupCache g_lookupCache = {sizeof(LookupCache), &setLookupCacheEnabled, &lookupCacheStats};

void* mainQueryInterface(void*, const char* name) {
    if (!name) return nullptr;
    if (equalsNoCase(name, kMainInterfaceName)) return &g_object;
    if (equalsNoCase(name, kBaseInterfaceName)) return &g_object.baseVtable;
    if (equalsNoCase(name, kStreamResolverName)) return const_cast<G64StreamResolver*>(state().async.resolver());
    if (equalsNoCase(name, kFilesAheadName)) return &g_filesAhead;
    if (equalsNoCase(name, kLookupCacheName)) return &g_lookupCache;
    if (equalsNoCase(name, kQueuedLoaderName)) return queuedLoaderInterface(state().fileSystem);
    return nullptr;
}

constexpr int kInitOk = 1;   // INIT_OK of InitReturnVal_t

int mainInit(void*) {
    Console::instance().registerPending();
    return kInitOk;
}

void mainShutdown(void*) { state().async.finishAll(INT_MIN); }

bool mainIsSteam(void*) { return false; }

// A map that is not a file on disk, such as one in a workshop addon, cannot be mounted where it is. The stock DLL then
// copies it out through the GAME paths to MOD's cache/map_pack.bsp and mounts the copy (filesystem_stdio 122D1). Returns
// the path to mount: the copy, or empty when the map could not be read or written.
std::string extractMapPack(const char* path) {
    constexpr const char* kMapPackCopy = "cache/map_pack.bsp";
    constexpr int kChunk = 4096;
    FileSystem& files = fileSystem();
    // Any map added drops the previous map pack (search_paths.cpp), and it may be mounted from the copy this overwrites.
    files.searchPaths().removeMapPacks();
    const std::unique_ptr<FileObject> source = files.open(path, "rb", "GAME");
    if (!source) {
        report("Couldn't open bsp %s for embedded pack file check\n", path);
        return {};
    }
    files.createDirHierarchy("cache", "MOD");
    const std::string target = files.writeTargetFor(kMapPackCopy, "MOD");
    const std::unique_ptr<FileObject> copy = target.empty() ? nullptr : files.open(target.c_str(), "wb", nullptr);
    if (!copy) {
        report("Couldn't write cache/map_pack.bsp to mount embedded content!\n");
        return {};
    }
    report("Extracting BSP to cache/map_pack.bsp in order to mount BSP embedded content...\n");
    std::vector<char> chunk(kChunk);
    for (int read; (read = source->read(chunk.data(), kChunk)) > 0;) {
        if (copy->write(chunk.data(), read) != read) {
            report("Couldn't write cache/map_pack.bsp to mount embedded content!\n");
            return {};
        }
    }
    return target;
}

void mainAddSearchPath(void*, const char* path, const char* pathId, int addType) {
    if (!path) return;
    if (endsWithNoCase(path, ".bsp") && GetFileAttributesA(makeAbsolutePath(path).c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::string copy = extractMapPack(path);
        if (copy.empty()) return;
        fileSystem().searchPaths().add(copy, pathId ? pathId : "", addType);
        return;
    }
    fileSystem().searchPaths().add(path, pathId ? pathId : "", addType);
}

bool mainRemoveSearchPath(void*, const char* path, const char* pathId) {
    return path && fileSystem().searchPaths().remove(path, pathId);
}

void mainRemoveAllSearchPaths(void*) { fileSystem().searchPaths().removeAll(); }

void mainRemoveSearchPaths(void*, const char* pathId) {
    if (pathId) fileSystem().searchPaths().removePathId(pathId);
}

void mainMarkPathIdByRequestOnly(void*, const char* pathId, bool requestOnly) {
    if (pathId) fileSystem().searchPaths().markRequestOnly(pathId, requestOnly);
}

const char* mainRelativePathToFullPath(void*, const char* name, const char* pathId, char* destination, int capacity, int filter,
                                       unsigned* pathType) {
    std::string fullPath;
    PathType type = kPathNormal;
    const bool found = name && fileSystem().relativeToFullPath(name, pathId, static_cast<PathFilter>(filter), fullPath, type);
    if (pathType) *pathType = type;
    if (!found) return nullptr;
    // A path that does not fit is cut, as the stock DLL does.
    if (capacity <= 0) return nullptr;
    const size_t length = std::min(fullPath.size(), static_cast<size_t>(capacity) - 1);
    std::memcpy(destination, fullPath.data(), length);
    destination[length] = '\0';
    return destination;
}

bool mainIsDirectory(void*, const char* name, const char* pathId) { return name && fileSystem().locateDirectory(name, pathId); }

bool mainEndOfFile(void*, void* file) { return file ? asFile(file)->atEnd() : true; }

char* mainReadLine(void*, char* output, int capacity, void* file) {
    return file ? asFile(file)->readLine(output, capacity) : nullptr;
}

const char* mainFindFirstEx(void*, const char* wildcard, const char* pathId, FindHandle* handle) {
    if (!wildcard) {
        *handle = kInvalidFindHandle;
        return nullptr;
    }
    return fileSystem().findFirst(wildcard, pathId, *handle);
}

const char* mainFindFirst(void* self, const char* wildcard, FindHandle* handle) {
    return mainFindFirstEx(self, wildcard, nullptr, handle);
}

const char* mainFindNext(void*, FindHandle handle) { return fileSystem().findNext(handle); }
bool mainFindIsDirectory(void*, FindHandle handle) { return fileSystem().findIsDirectory(handle); }
void mainFindClose(void*, FindHandle handle) { fileSystem().findClose(handle); }

const char* mainGetLocalPath(void* self, const char* name, char* destination, int capacity) {
    return mainRelativePathToFullPath(self, name, nullptr, destination, capacity, kFilterNone, nullptr);
}

bool mainFullPathToRelativePathEx(void*, const char* fullPath, const char* pathId, char* destination, int capacity) {
    if (!fullPath) return false;
    std::string relative;
    const bool underSearchPath = fileSystem().fullToRelativePath(fullPath, pathId, relative);
    return copyOut(relative, destination, capacity) && underSearchPath;
}

bool mainFullPathToRelativePath(void* self, const char* fullPath, char* destination, int capacity) {
    return mainFullPathToRelativePathEx(self, fullPath, nullptr, destination, capacity);
}

void* mainOpenEx(void*, const char* name, const char* options, unsigned /*flags*/, const char* pathId, char** resolvedName) {
    if (!resolvedName) return baseOpen(nullptr, name, options, pathId);
    *resolvedName = nullptr;
    std::string resolved;
    std::unique_ptr<FileObject> file = fileSystem().openResolved(name, options, pathId, resolved);
    if (file && !resolved.empty()) *resolvedName = g64sdk::duplicateToGameMemory(resolved.c_str(), resolved.size());
    return file.release();
}

int mainReadEx(void*, void* output, int destinationSize, int size, void* file) {
    return file ? asFile(file)->read(output, std::min(destinationSize, size)) : 0;
}

bool mainReadToBuffer(void*, void* file, UtlBuffer* buffer, int maxBytes, AllocFunc alloc) {
    return file && fileSystem().readIntoBuffer(*asFile(file), *buffer, maxBytes, alloc);
}

void* mainAllocOptimalReadBuffer(void*, void* /*file*/, unsigned size, unsigned offset) {
    return allocateReadBuffer(static_cast<size_t>(size) + offset);
}

void mainFreeOptimalReadBuffer(void*, void* buffer) { freeReadBuffer(buffer); }

int mainAsyncReadMultiple(void*, const FileAsyncRequest* requests, int count, AsyncJob** controls) {
    AsyncStatus overall = AsyncStatus::Ok;
    for (int i = 0; i < count; ++i) {
        const AsyncStatus submitted = state().async.submit(requests[i], controls ? &controls[i] : nullptr);
        if (submitted != AsyncStatus::Ok) overall = submitted;
    }
    return static_cast<int>(overall);
}

int mainAsyncReadMultipleCreditAlloc(void* self, const FileAsyncRequest* requests, int count, const char* /*file*/, int /*line*/,
                                     AsyncJob** controls) {
    return mainAsyncReadMultiple(self, requests, count, controls);
}

void mainAsyncFinishAll(void*, int priority) { state().async.finishAll(priority); }

void mainAsyncFinishAllWrites(void*) { state().async.finishAll(INT_MIN); }

// The stock slot with `wait` false only raises the job's priority to the highest and returns Ok; the job is not waited for.
constexpr int kHighestPriority = INT_MAX;

int mainAsyncFinish(void*, AsyncJob* job, bool wait) {
    if (!wait) {
        AsyncEngine::setPriority(job, kHighestPriority);
        return static_cast<int>(AsyncStatus::Ok);
    }
    return static_cast<int>(AsyncEngine::finish(job, true));
}

int mainAsyncGetResult(void*, AsyncJob* job, void** data, int* size) {
    return static_cast<int>(AsyncEngine::getResult(job, data, size));
}

int mainAsyncAbort(void*, AsyncJob* job) { return static_cast<int>(AsyncEngine::abort(job)); }
int mainAsyncStatus(void*, AsyncJob* job) { return static_cast<int>(AsyncEngine::status(job)); }
// A null control does nothing, as in the stock slots: the engine releases a sound's control again once it is loaded,
// after it has set its copy to null (engine BlockingGetDataPointer).
void mainAsyncAddRef(void*, AsyncJob* job) {
    if (job) job->addRef();
}
void mainAsyncRelease(void*, AsyncJob* job) {
    if (job) job->release();
}

// The stock DLL counts changes of the search paths in a plain integer and hands it out as it is.
std::atomic<int> g_generation{0};

int mainGenerationCounterIncrement(void*) { return ++g_generation; }
int mainGenerationCounterGet(void*) { return g_generation.load(); }

// AddVPKFile enters a VPK as a search path with the path ID the caller names. The name may omit its ".vpk".
void mainAddVpkFile(void*, const char* path, const char* pathId, int addType) {
    if (!path) return;
    std::string pack = path;
    if (!endsWithNoCase(pack, ".vpk")) pack += ".vpk";
    fileSystem().searchPaths().add(pack, pathId ? pathId : "", addType);
}

// ---------------------------------------------------------------------------------------------
// Key values and the GMod search path set

// The IBaseFileSystem interface of the object: the KeyValues class reads through it.
void* baseInterface() { return &g_object.baseVtable; }

// Slot 75 only interns the name of the compiled archive; nothing in this DLL reads a compiled key-value archive back.
void mainLoadCompiledKeyValues(void*, int /*type*/, const char* archiveName) {
    if (archiveName) fileSystem().names().findOrAdd(archiveName);
}

bool mainLoadKeyValuesInto(void*, void* keyValues, int /*type*/, const char* resourceName, const char* pathId) {
    if (!keyValues || !resourceName) return false;
    const KeyValuesFileName file = parseKeyValuesFileName(resourceName, pathId);
    return loadKeyValuesFromFile(baseInterface(), keyValues, file.name, file.pathId);
}

void* mainLoadKeyValuesNew(void*, int /*type*/, const char* resourceName, const char* pathId) {
    return resourceName ? newKeyValuesFromFile(baseInterface(), resourceName, pathId) : nullptr;
}

bool mainExtractRootKeyName(void*, int /*type*/, char* rootName, size_t capacity, const char* resourceName, const char* pathId) {
    if (!rootName || !resourceName) return false;
    const KeyValuesFileName file = parseKeyValuesFileName(resourceName, pathId);
    return extractRootKeyName(&g_object, baseInterface(), file.name, file.pathId, rootName, capacity);
}

void mainBuildSearchPaths(void*, const char* installDirectory, const char* gameDirectory) {
    if (installDirectory && gameDirectory) buildSearchPaths(fileSystem(), baseInterface(), gameDepot(), installDirectory, gameDirectory);
}

void mainSlot123(void*) {}

bool mainGetCurrentDirectory(void*, char* destination, int capacity) {
    if (capacity <= 0) return false;
    const DWORD length = GetCurrentDirectoryA(static_cast<DWORD>(capacity), destination);
    return length > 0 && length < static_cast<DWORD>(capacity);
}

// The stock slot answers true whatever the name: nothing is ever fetched from a network or a disc here.
bool mainIsFileImmediatelyAvailable(void*, const char*, const char*) { return true; }


// ---------------------------------------------------------------------------------------------
// File management

int mainGetSearchPath(void*, const char* pathId, bool includePacks, char* destination, int capacity) {
    std::string list;
    const size_t length = fileSystem().searchPathList(pathId, includePacks, list);
    if (capacity > 0 && destination) {
        const size_t copied = std::min(length, static_cast<size_t>(capacity) - 1);
        std::memcpy(destination, list.data(), copied);
        destination[copied] = '\0';
    }
    return static_cast<int>(length) + 1;   // the stock slot counts the terminator
}

bool mainRemoveFile(void*, const char* name, const char* pathId) { return name && fileSystem().removeFile(name, pathId); }

bool mainRenameFile(void*, const char* from, const char* to, const char* pathId) {
    return from && to && fileSystem().renameFile(from, to, pathId);
}

void mainCreateDirHierarchy(void*, const char* path, const char* pathId) {
    if (path) fileSystem().createDirHierarchy(path, pathId);
}

// The text of ctime without its line feed, written to the caller's buffer.
const char* mainFileTimeToString(void*, char* destination, int capacity, long fileTime) {
    if (!destination || capacity <= 0) return nullptr;
    const __time64_t seconds = fileTime;
    char text[32];
    if (_ctime64_s(text, sizeof text, &seconds) != 0) text[0] = '\0';
    char* const lineFeed = std::strchr(text, '\n');
    if (lineFeed) *lineFeed = '\0';
    std::snprintf(destination, static_cast<size_t>(capacity), "%s", text);
    return destination;
}

// Stock 231B0 hands this to setvbuf: no buffer for zero bytes, the 32 KiB one for any other size.
void mainSetBufferSize(void*, void* file, unsigned bytes) {
    if (file) asFile(file)->setBuffered(bytes != 0);
}
bool mainIsOk(void*, void* file) { return file != nullptr; }

int mainFPrintf(void*, void* file, const char* format, ...) {
    if (!file || !format) return -1;
    va_list arguments;
    va_start(arguments, format);
    va_list measuring;
    va_copy(measuring, arguments);
    const int length = std::vsnprintf(nullptr, 0, format, measuring);
    va_end(measuring);
    int written = -1;
    if (length >= 0) {
        std::string text(static_cast<size_t>(length) + 1, '\0');
        std::vsnprintf(text.data(), text.size(), format, arguments);
        // The stock DLL prints into the stream (29B10), which takes the text byte by byte through its buffer. A write does
        // the same with a block shorter than the buffer of a file being written, and hands part of a longer one to the
        // file directly.
        constexpr int kPiece = 0x4000;
        written = 0;
        for (int at = 0; at < length; at += kPiece) written += asFile(file)->write(text.data() + at, std::min(kPiece, length - at));
    }
    va_end(arguments);
    return written;
}

void* mainLoadModule(void*, const char* name, const char* pathId, bool /*validatedOnly*/) {
    return name ? fileSystem().loadModule(name, pathId) : nullptr;
}

void mainUnloadModule(void*, void* module) {
    if (module) FreeLibrary(static_cast<HMODULE>(module));
}

FileNameHandle mainFindOrAddFileName(void*, const char* name) { return name ? fileSystem().names().findOrAdd(name) : kNoFileName; }
FileNameHandle mainFindFileName(void*, const char* name) { return name ? fileSystem().names().find(name) : kNoFileName; }

// The handle is passed by reference, as GetPathIndex takes it: the stock String reads its two 16-bit symbols through the pointer.
bool mainString(void*, const FileNameHandle* handle, char* destination, int capacity) {
    if (capacity > 0 && destination) destination[0] = '\0';
    std::string text;
    return handle && fileSystem().names().toString(*handle, text) && copyOut(text, destination, capacity);
}

int mainGetPathIndex(void*, const FileNameHandle& handle) { return NameTable::pathIndexOf(handle); }

bool mainFixUpPath(void*, const char* path, char* destination, int capacity) {
    return path && copyOut(fileSystem().fixUpPath(path), destination, capacity);
}

int mainReadFileEx(void*, const char* name, const char* pathId, void** buffer, bool nullTerminate, bool optimalAlloc,
                   int maxBytes, int startingByte, AllocFunc alloc) {
    if (!name || !buffer) return 0;
    const std::unique_ptr<FileObject> file = fileSystem().open(name, "rb", pathId);
    if (!file) return 0;
    int count = static_cast<int>(file->size());
    if (maxBytes > 0) {
        count = std::min(count, maxBytes);
        if (nullTerminate) --count;
    }
    if (count <= 0) return 0;
    const int capacity = count + (nullTerminate ? 1 : 0);
    if (!*buffer) {
        if (alloc) *buffer = alloc(name, static_cast<unsigned>(capacity));
        else if (optimalAlloc) *buffer = allocateReadBuffer(static_cast<size_t>(capacity));
        else *buffer = g64sdk::allocateGameMemory(static_cast<size_t>(capacity));
        if (!*buffer) return 0;
    }
    if (startingByte) file->seek(startingByte, SeekOrigin::Head);
    const int read = file->read(*buffer, count);
    if (nullTerminate) static_cast<char*>(*buffer)[std::max(read, 0)] = '\0';
    return read;
}

bool mainGetFileTypeForFullPath(void*, const char* fullPath, wchar_t* destination, size_t capacityBytes) {
    if (!fullPath || !destination || capacityBytes < sizeof(wchar_t)) return false;
    wchar_t widePath[MAX_PATH];
    if (MultiByteToWideChar(CP_ACP, 0, fullPath, -1, widePath, MAX_PATH) == 0) return false;
    SHFILEINFOW info = {};
    if (!SHGetFileInfoW(widePath, FILE_ATTRIBUTE_NORMAL, &info, sizeof info, SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES)) return false;
    wcsncpy_s(destination, capacityBytes / sizeof(wchar_t), info.szTypeName, _TRUNCATE);
    return true;
}

// Reads are not aligned to sectors here, so any offset, size and buffer alignment will do: the stock DLL reports 1 as well.
bool mainGetOptimalIoConstraints(void*, void*, unsigned* offsetAlignment, unsigned* sizeAlignment, unsigned* bufferAlignment) {
    if (offsetAlignment) *offsetAlignment = 1;
    if (sizeAlignment) *sizeAlignment = 1;
    if (bufferAlignment) *bufferAlignment = 1;
    return false;
}

long mainGetPathTime(void*, const char* name, const char* pathId) {
    int64_t seconds = 0;
    return name && fileSystem().fileTime(name, pathId, seconds) ? static_cast<long>(seconds) : 0;
}

int mainGetDvdMode(void*) { return 0; }
void mainEnableWhitelistFileTracking(void*, bool, bool, bool) {}
void mainRegisterFileWhitelist(void*, void*, void** filesToReload) {
    if (filesToReload) *filesToReload = nullptr;
}
void mainNoOp(void*) {}
void mainNoOpOne(void*, void*) {}

int g_whitelistSpewFlags = 0;
int mainGetWhitelistSpewFlags(void*) { return g_whitelistSpewFlags; }
void mainSetWhitelistSpewFlags(void*, int flags) { g_whitelistSpewFlags = flags; }

// The warning level and the callbacks are kept as the stock DLL keeps them. None of them is called: this DLL reports
// through report(), and a registered logging function would have to be called from every open.
int g_warningLevel = 0;
void* g_warningFunction = nullptr;
std::mutex g_loggingMutex;
std::vector<void*> g_loggingFunctions;

void mainSetWarningFunc(void*, void* function) { g_warningFunction = function; }
void mainSetWarningLevel(void*, int level) { g_warningLevel = level; }

void mainAddLoggingFunc(void*, void* function) {
    std::lock_guard<std::mutex> lock(g_loggingMutex);
    g_loggingFunctions.push_back(function);
}

void mainRemoveLoggingFunc(void*, void* function) {
    std::lock_guard<std::mutex> lock(g_loggingMutex);
    const auto found = std::find(g_loggingFunctions.begin(), g_loggingFunctions.end(), function);
    if (found != g_loggingFunctions.end()) g_loggingFunctions.erase(found);
}

// The statistics block of the SDK: counters that this DLL does not keep, so they stay at zero.
struct FilesystemStatistics {
    unsigned reads, writes, bytesRead, bytesWritten, seeks;
};
FilesystemStatistics g_statistics;
const FilesystemStatistics* mainGetFilesystemStatistics(void*) { return &g_statistics; }

// The "wait for resources" group has nothing to wait for: files are always local.
int mainWaitForResources(void*, const char*) { return 1; }
bool mainGetWaitForResourcesProgress(void*, int, float* progress, bool* complete) {
    if (progress) *progress = 0.0f;
    if (complete) *complete = true;
    return true;
}
void mainCancelWaitForResources(void*, int) {}
int mainHintResourceNeed(void*, const char*, int) { return 0; }
void mainGetLocalCopy(void*, const char*) {}
void mainPrintOpenedFiles(void*) {}

void* g_installedDirtyDiskFunction = nullptr;
void mainInstallDirtyDiskReportFunc(void*, void* function) { g_installedDirtyDiskFunction = function; }

void mainSetGlobal113(void*, void* game) { setGameInterface(game); }

// Finishes every request, then drops the search paths that belong to the store id. Search paths here carry no store id,
// so only the first half is done.
void mainRemoveSearchPathsByStoreId(void*, int storeId) {
    state().async.finishAll(INT_MIN);
    fileSystem().searchPaths().removeStoreId(storeId);
}

// ---------------------------------------------------------------------------------------------
// Asynchronous writes and the rest of the async group

int mainAsyncWrite(void*, const char* name, const void* source, int bytes, bool freeMemory, bool append, AsyncJob** control) {
    if (control) *control = nullptr;
    if (!name) return static_cast<int>(AsyncStatus::Failure);
    const AsyncStatus status = state().async.submitWrite(name, source, bytes, append, control);
    if (freeMemory && source) g64sdk::freeGameMemory(const_cast<void*>(source));
    return static_cast<int>(status);
}

int mainAsyncWriteFile(void*, const char* name, const UtlBuffer* source, int bytes, bool /*freeMemory*/, bool append, AsyncJob** control) {
    if (control) *control = nullptr;
    if (!name || !source) return static_cast<int>(AsyncStatus::Failure);
    return static_cast<int>(state().async.submitWrite(name, source->memory, std::min(bytes, source->put), append, control));
}

int mainAsyncAppend(void* self, const char* name, const void* source, int bytes, bool freeMemory, AsyncJob** control) {
    return mainAsyncWrite(self, name, source, bytes, freeMemory, true, control);
}

int mainAsyncAppendFile(void*, const char* target, const char* source, AsyncJob** control) {
    if (control) *control = nullptr;
    if (!target || !source) return static_cast<int>(AsyncStatus::Failure);
    return static_cast<int>(state().async.submitAppendFile(target, source, control));
}

int mainAsyncFlush(void*) {
    state().async.abortAll();
    return static_cast<int>(AsyncStatus::Ok);
}

bool mainAsyncSuspend(void*) {
    state().async.suspend();
    return true;
}

bool mainAsyncResume(void*) {
    state().async.resume();
    return true;
}

// Requests are not issued through a file handle in this DLL: the handle is the stock DLL's "pool is off" value.
constexpr unsigned short kNoAsyncFile = 0xFFFF;

int mainAsyncBeginRead(void*, const char*, unsigned short* handle) {
    if (handle) *handle = kNoAsyncFile;
    return static_cast<int>(AsyncStatus::Ok);
}

int mainAsyncEndRead(void*, unsigned short) { return static_cast<int>(AsyncStatus::Ok); }

int mainAsyncSetPriority(void*, AsyncJob* job, int priority) {
    AsyncEngine::setPriority(job, priority);
    return static_cast<int>(AsyncStatus::Ok);
}

// ---------------------------------------------------------------------------------------------
// Memory files and file caches

bool mainRegisterMemoryFile(void*, MemoryFileBacking* backing, MemoryFileBacking** existing) {
    if (existing) *existing = nullptr;
    MemoryFileBacking* discarded = nullptr;
    return backing && fileSystem().memoryFiles().registerFile(backing, existing ? existing : &discarded);
}

void mainUnregisterMemoryFile(void*, MemoryFileBacking* backing) {
    if (backing) fileSystem().memoryFiles().unregisterFile(backing);
}

void* mainCreateFileCache(void*) { return state().fileCaches.create(); }

void mainAddFilesToFileCache(void*, void* cache, const char** names, int count, const char* /*pathId*/) {
    if (cache && names && count > 0) state().fileCaches.addFiles(cache, names, count);
}

bool mainIsFileCacheFileLoaded(void*, void*, const char* name) { return name && fileSystem().memoryFiles().contains(name); }
bool mainIsFileCacheLoaded(void*, void* cache) { return cache && state().fileCaches.isLoaded(cache); }

void mainDestroyFileCache(void*, void* cache) {
    if (cache) state().fileCaches.destroy(cache);
}

void mainNotifyFileUnloaded(void*, const char*, const char*) {}

// ---------------------------------------------------------------------------------------------
// The stdio layer

void* stdioOpen(void*, const char* path, const char* mode, unsigned flags, int64_t* size) { return stdio::open(path, mode, flags, size); }
void stdioSetBufferSize(void*, void* file, unsigned bytes) { stdio::setBufferSize(file, bytes); }
void stdioClose(void*, void* file) { stdio::close(file); }
int stdioSeek(void*, void* file, int64_t position, int origin) { return stdio::seek(file, position, origin); }
int64_t stdioTell(void*, void* file) { return stdio::tell(file); }
int stdioAtEnd(void*, void* file) { return stdio::atEnd(file); }
size_t stdioRead(void*, void* destination, size_t destinationSize, size_t size, void* file) {
    return stdio::read(destination, destinationSize, size, file);
}
size_t stdioWrite(void*, const void* source, size_t size, void* file) { return stdio::write(source, size, file); }
bool stdioSetMode(void*, void* file, int mode) { return stdio::setMode(file, mode); }
int stdioFormatted(void*, void* file, const char* format, va_list arguments) { return stdio::formatted(file, format, arguments); }
int stdioError(void*, void* file) { return stdio::error(file); }
int stdioFlush(void*, void* file) { return stdio::flush(file); }
char* stdioReadLine(void*, char* destination, int capacity, void* file) { return stdio::readLine(destination, capacity, file); }
int stdioStatus(void*, const char* path, void* result, bool* /*fromSteamCache*/) { return stdio::status(path, result); }
int stdioChangeMode(void*, const char* path, int mode) { return stdio::changeMode(path, mode); }
void* stdioFindFirst(void*, const char* pattern, WIN32_FIND_DATAA* data) { return stdio::findFirst(pattern, data); }
bool stdioFindNext(void*, void* handle, WIN32_FIND_DATAA* data) { return stdio::findNext(handle, data); }
bool stdioFindClose(void*, void* handle) { return stdio::findClose(handle); }
size_t stdioSectorSize(void*, void* file) { return stdio::sectorSize(file); }

// ---------------------------------------------------------------------------------------------
// The base interface's file attributes

bool basePrecache(void*, const char* name, const char* pathId) {
    Location location;
    return name && fileSystem().locateFile(name, pathId, kFilterNone, location);
}

bool baseIsFileWritable(void*, const char* name, const char* pathId) { return name && fileSystem().isFileWritable(name, pathId); }

bool baseSetFileWritable(void*, const char* name, bool writable, const char* pathId) {
    return name && fileSystem().setFileWritable(name, writable, pathId);
}

long baseGetFileTime(void*, const char* name, const char* pathId) { return mainGetPathTime(nullptr, name, pathId); }

template <class Function>
void setSlot(void** table, int slot, Function function) {
    table[slot] = reinterpret_cast<void*>(function);
}

void buildVtables() {
    fillUnimplementedMain(std::make_integer_sequence<int, kMainSlotCount>());
    fillUnimplementedBase(std::make_integer_sequence<int, kBaseSlotCount>());
    initSubsystems(fileSystem());
    createFileSystemConsoleObjects({[] { state().async.suspend(); }, [] { state().async.resume(); }});

    void** main = g_mainVtable;
    setSlot(main, slot::Connect, &mainConnect);
    setSlot(main, slot::Disconnect, &mainDisconnect);
    setSlot(main, slot::QueryInterface, &mainQueryInterface);
    setSlot(main, slot::Init, &mainInit);
    setSlot(main, slot::Shutdown, &mainShutdown);
    setSlot(main, slot::IsSteam, &mainIsSteam);
    setSlot(main, slot::AddSearchPath, &mainAddSearchPath);
    setSlot(main, slot::RemoveSearchPath, &mainRemoveSearchPath);
    setSlot(main, slot::RemoveAllSearchPaths, &mainRemoveAllSearchPaths);
    setSlot(main, slot::RemoveSearchPaths, &mainRemoveSearchPaths);
    setSlot(main, slot::MarkPathIDByRequestOnly, &mainMarkPathIdByRequestOnly);
    setSlot(main, slot::RelativePathToFullPath, &mainRelativePathToFullPath);
    setSlot(main, slot::IsDirectory, &mainIsDirectory);
    setSlot(main, slot::EndOfFile, &mainEndOfFile);
    setSlot(main, slot::ReadLine, &mainReadLine);
    setSlot(main, slot::FindFirst, &mainFindFirst);
    setSlot(main, slot::FindNext, &mainFindNext);
    setSlot(main, slot::FindIsDirectory, &mainFindIsDirectory);
    setSlot(main, slot::FindClose, &mainFindClose);
    setSlot(main, slot::FindFirstEx, &mainFindFirstEx);
    setSlot(main, slot::GetLocalPath, &mainGetLocalPath);
    setSlot(main, slot::FullPathToRelativePath, &mainFullPathToRelativePath);
    setSlot(main, slot::AsyncReadMultiple, &mainAsyncReadMultiple);
    setSlot(main, slot::AsyncFinishAll, &mainAsyncFinishAll);
    setSlot(main, slot::AsyncFinishAllWrites, &mainAsyncFinishAllWrites);
    setSlot(main, slot::AsyncFinish, &mainAsyncFinish);
    setSlot(main, slot::AsyncGetResult, &mainAsyncGetResult);
    setSlot(main, slot::AsyncAbort, &mainAsyncAbort);
    setSlot(main, slot::AsyncStatus, &mainAsyncStatus);
    setSlot(main, slot::AsyncAddRef, &mainAsyncAddRef);
    setSlot(main, slot::AsyncRelease, &mainAsyncRelease);
    setSlot(main, slot::OpenEx, &mainOpenEx);
    setSlot(main, slot::ReadEx, &mainReadEx);
    setSlot(main, slot::AsyncReadMultipleCreditAlloc, &mainAsyncReadMultipleCreditAlloc);
    setSlot(main, slot::ReadToBuffer, &mainReadToBuffer);
    setSlot(main, slot::AllocOptimalReadBuffer, &mainAllocOptimalReadBuffer);
    setSlot(main, slot::FreeOptimalReadBuffer, &mainFreeOptimalReadBuffer);
    setSlot(main, slot::FullPathToRelativePathEx, &mainFullPathToRelativePathEx);
    setSlot(main, slot::CurrentDirectory, &mainGetCurrentDirectory);
    setSlot(main, slot::IsFileImmediatelyAvailable, &mainIsFileImmediatelyAvailable);
    setSlot(main, slot::GetAddonSystem, &mainGetAddonSystem);
    setSlot(main, slot::GetGamemodeSystem, &mainGetGamemodeSystem);
    setSlot(main, slot::GetGameDepotSystem, &mainGetGameDepotSystem);
    setSlot(main, slot::GetLegacyAddons, &mainGetLegacyAddons);
    setSlot(main, slot::GetLanguage, &mainGetLanguage);
    setSlot(main, slot::GenerationCounterIncrement, &mainGenerationCounterIncrement);
    setSlot(main, slot::GenerationCounterGet, &mainGenerationCounterGet);
    setSlot(main, slot::AddVPKFile, &mainAddVpkFile);
    setSlot(main, slot::LoadCompiledKeyValues, &mainLoadCompiledKeyValues);
    setSlot(main, slot::LoadKeyValuesInto, &mainLoadKeyValuesInto);
    setSlot(main, slot::LoadKeyValuesNew, &mainLoadKeyValuesNew);
    setSlot(main, slot::ExtractRootKeyName, &mainExtractRootKeyName);
    setSlot(main, slot::BuildSearchPaths, &mainBuildSearchPaths);
    setSlot(main, slot::Slot123, &mainSlot123);

    setSlot(main, slot::GetSearchPath, &mainGetSearchPath);
    setSlot(main, slot::RemoveFile, &mainRemoveFile);
    setSlot(main, slot::RenameFile, &mainRenameFile);
    setSlot(main, slot::CreateDirHierarchy, &mainCreateDirHierarchy);
    setSlot(main, slot::FileTimeToString, &mainFileTimeToString);
    setSlot(main, slot::SetBufferSize, &mainSetBufferSize);
    setSlot(main, slot::IsOk, &mainIsOk);
    setSlot(main, slot::FPrintf, &mainFPrintf);
    setSlot(main, slot::LoadModule, &mainLoadModule);
    setSlot(main, slot::UnloadModule, &mainUnloadModule);
    setSlot(main, slot::FindOrAddFileName, &mainFindOrAddFileName);
    setSlot(main, slot::String, &mainString);
    setSlot(main, slot::AsyncAppend, &mainAsyncAppend);
    setSlot(main, slot::AsyncAppendFile, &mainAsyncAppendFile);
    setSlot(main, slot::AsyncFlush, &mainAsyncFlush);
    setSlot(main, slot::AsyncSuspend, &mainAsyncSuspend);
    setSlot(main, slot::AsyncResume, &mainAsyncResume);
    setSlot(main, slot::AsyncBeginRead, &mainAsyncBeginRead);
    setSlot(main, slot::AsyncEndRead, &mainAsyncEndRead);
    setSlot(main, slot::AsyncSetPriority, &mainAsyncSetPriority);
    setSlot(main, slot::WaitForResources, &mainWaitForResources);
    setSlot(main, slot::GetWaitForResourcesProgress, &mainGetWaitForResourcesProgress);
    setSlot(main, slot::CancelWaitForResources, &mainCancelWaitForResources);
    setSlot(main, slot::HintResourceNeed, &mainHintResourceNeed);
    setSlot(main, slot::GetLocalCopy, &mainGetLocalCopy);
    setSlot(main, slot::PrintOpenedFiles, &mainPrintOpenedFiles);
    setSlot(main, slot::SetWarningFunc, &mainSetWarningFunc);
    setSlot(main, slot::SetWarningLevel, &mainSetWarningLevel);
    setSlot(main, slot::AddLoggingFunc, &mainAddLoggingFunc);
    setSlot(main, slot::RemoveLoggingFunc, &mainRemoveLoggingFunc);
    setSlot(main, slot::GetFilesystemStatistics, &mainGetFilesystemStatistics);
    setSlot(main, slot::ReadFileEx, &mainReadFileEx);
    setSlot(main, slot::FindFileName, &mainFindFileName);
    setSlot(main, slot::AsyncWrite, &mainAsyncWrite);
    setSlot(main, slot::AsyncWriteFile, &mainAsyncWriteFile);
    setSlot(main, slot::GetFileTypeForFullPath, &mainGetFileTypeForFullPath);
    setSlot(main, slot::GetOptimalIOConstraints, &mainGetOptimalIoConstraints);
    setSlot(main, slot::GetPathIndex, &mainGetPathIndex);
    setSlot(main, slot::GetPathTime, &mainGetPathTime);
    setSlot(main, slot::GetDVDMode, &mainGetDvdMode);
    setSlot(main, slot::EnableWhitelistFileTracking, &mainEnableWhitelistFileTracking);
    setSlot(main, slot::RegisterFileWhitelist, &mainRegisterFileWhitelist);
    setSlot(main, slot::CacheFileCRCs, &mainNoOpOne);
    setSlot(main, slot::GetWhitelistSpewFlags, &mainGetWhitelistSpewFlags);
    setSlot(main, slot::SetWhitelistSpewFlags, &mainSetWhitelistSpewFlags);
    setSlot(main, slot::InstallDirtyDiskReportFunc, &mainInstallDirtyDiskReportFunc);
    setSlot(main, slot::CreateFileCache, &mainCreateFileCache);
    setSlot(main, slot::AddFilesToFileCache, &mainAddFilesToFileCache);
    setSlot(main, slot::IsFileCacheFileLoaded, &mainIsFileCacheFileLoaded);
    setSlot(main, slot::IsFileCacheLoaded, &mainIsFileCacheLoaded);
    setSlot(main, slot::DestroyFileCache, &mainDestroyFileCache);
    setSlot(main, slot::RegisterMemoryFile, &mainRegisterMemoryFile);
    setSlot(main, slot::UnregisterMemoryFile, &mainUnregisterMemoryFile);
    setSlot(main, slot::NotifyFileUnloaded, &mainNotifyFileUnloaded);
    setSlot(main, slot::RemoveSearchPathsByStoreId, &mainRemoveSearchPathsByStoreId);
    setSlot(main, slot::SetGlobal113, &mainSetGlobal113);
    setSlot(main, slot::FixUpPath, &mainFixUpPath);
    setSlot(main, slot::StdioFirst + 0, &stdioOpen);
    setSlot(main, slot::StdioFirst + 1, &stdioSetBufferSize);
    setSlot(main, slot::StdioFirst + 2, &stdioClose);
    setSlot(main, slot::StdioFirst + 3, &stdioSeek);
    setSlot(main, slot::StdioFirst + 4, &stdioTell);
    setSlot(main, slot::StdioFirst + 5, &stdioAtEnd);
    setSlot(main, slot::StdioFirst + 6, &stdioRead);
    setSlot(main, slot::StdioFirst + 7, &stdioWrite);
    setSlot(main, slot::StdioFirst + 8, &stdioSetMode);
    setSlot(main, slot::StdioFirst + 9, &stdioFormatted);
    setSlot(main, slot::StdioFirst + 10, &stdioError);
    setSlot(main, slot::StdioFirst + 11, &stdioFlush);
    setSlot(main, slot::StdioFirst + 12, &stdioReadLine);
    setSlot(main, slot::StdioFirst + 13, &stdioStatus);
    setSlot(main, slot::StdioFirst + 14, &stdioChangeMode);
    setSlot(main, slot::StdioFirst + 15, &stdioFindFirst);
    setSlot(main, slot::StdioFirst + 16, &stdioFindNext);
    setSlot(main, slot::StdioFirst + 17, &stdioFindClose);
    setSlot(main, slot::StdioFirst + 18, &stdioSectorSize);
    static_assert(slot::StdioFirst + 18 == slot::StdioLast, "one function per stdio slot");

    void** base = g_baseVtable;
    setSlot(base, baseslot::Read, &baseRead);
    setSlot(base, baseslot::Write, &baseWrite);
    setSlot(base, baseslot::Open, &baseOpen);
    setSlot(base, baseslot::Close, &baseClose);
    setSlot(base, baseslot::Seek, &baseSeek);
    setSlot(base, baseslot::Tell, &baseTell);
    setSlot(base, baseslot::SizeByName, &baseSizeOfName);
    setSlot(base, baseslot::SizeByHandle, &baseSizeOfHandle);
    setSlot(base, baseslot::Flush, &baseFlush);
    setSlot(base, baseslot::Precache, &basePrecache);
    setSlot(base, baseslot::IsFileWritable, &baseIsFileWritable);
    setSlot(base, baseslot::SetFileWritable, &baseSetFileWritable);
    setSlot(base, baseslot::GetFileTime, &baseGetFileTime);
    setSlot(base, baseslot::FileExists, &baseFileExists);
    setSlot(base, baseslot::ReadFile, &baseReadFile);
    setSlot(base, baseslot::WriteFile, &baseWriteFile);
}

// The engine offers every module the names it looks for, so an unknown name is reported once, not on every probe.
void reportUnknownInterface(const char* name) {
    static std::mutex mutex;
    static std::unordered_set<std::string> reported;
    std::lock_guard<std::mutex> lock(mutex);
    if (reported.insert(name ? name : "").second)
        report("filesystem: CreateInterface(%s): this build serves only %s, %s, %s, %s, %s and %s\n", name ? name : "null", kMainInterfaceName,
               kBaseInterfaceName, kQueuedLoaderName, kStreamResolverName, kFilesAheadName, kLookupCacheName);
}

}   // namespace
}   // namespace g64fs

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    using namespace g64fs;
    constexpr int kInterfaceOk = 0;
    constexpr int kInterfaceFailed = 1;
    static std::once_flag tablesBuilt;
    std::call_once(tablesBuilt, buildVtables);

    void* const found = mainQueryInterface(nullptr, name);
    if (!found) reportUnknownInterface(name);
    if (returnCode) *returnCode = found ? kInterfaceOk : kInterfaceFailed;
    return found;
}

namespace g64fs {

// The IBaseFileSystem interface of this DLL for the subsystems, which read key-value files through it.
void* gameBaseInterface() { return baseInterface(); }

}   // namespace g64fs
