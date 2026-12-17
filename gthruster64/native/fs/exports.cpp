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
#include "file_system.h"
#include "path.h"
#include "report.h"
#include "slots.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <iterator>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

namespace g64fs {
namespace {

struct State {
    FileSystem fileSystem;
    AsyncEngine async{fileSystem};
};

State& state() {
    static State* const instance = new State();   // lives until the process ends: async workers may outlive any static destructor
    return *instance;
}

FileSystem& fileSystem() { return state().fileSystem; }

struct InterfaceObject {
    void** mainVtable;   // +0: VFileSystem022
    void** baseVtable;   // +8: VBaseFileSystem011
};

void* g_mainVtable[kMainSlotCount];
void* g_baseVtable[kBaseSlotCount];
InterfaceObject g_object = {g_mainVtable, g_baseVtable};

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

// ---------------------------------------------------------------------------------------------
// The GMod subsystem objects behind slots 114-118. Their slots are not known well enough to implement, but the
// caller gets an object whose every slot reports once and fails, not a null pointer to call through.

struct SubsystemShape {
    const char* name;
    int slotCount;
};
constexpr SubsystemShape kSubsystems[] = {
    {"Addon", 34}, {"Gamemode", 10}, {"GameDepot", 7}, {"LegacyAddons", 2}, {"Language", 5},
};
constexpr int kMaxSubsystemSlots = 34;

std::atomic<bool> g_subsystemReported[std::size(kSubsystems)][kMaxSubsystemSlots];

template <int Subsystem, int Slot>
int64_t unimplementedSubsystemSlot() {
    if (!g_subsystemReported[Subsystem][Slot].exchange(true))
        report("filesystem: slot %d of the %s object is not implemented in this build\n", Slot, kSubsystems[Subsystem].name);
    return 0;
}

template <int Subsystem, int... Slots>
void fillSubsystem(void** table, std::integer_sequence<int, Slots...>) {
    ((table[Slots] = reinterpret_cast<void*>(&unimplementedSubsystemSlot<Subsystem, Slots>)), ...);
}

struct SubsystemObject {
    void** vtable;
};
void* g_subsystemVtables[std::size(kSubsystems)][kMaxSubsystemSlots];
SubsystemObject g_subsystems[std::size(kSubsystems)];

template <int... Subsystems>
void buildSubsystems(std::integer_sequence<int, Subsystems...>) {
    ((fillSubsystem<Subsystems>(g_subsystemVtables[Subsystems], std::make_integer_sequence<int, kMaxSubsystemSlots>()),
      g_subsystems[Subsystems].vtable = g_subsystemVtables[Subsystems]), ...);
}

template <int Subsystem>
void* mainGetSubsystem(void*) { return &g_subsystems[Subsystem]; }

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
    Location location;
    return name && fileSystem().locateFile(name, pathId, kFilterNone, location) ? static_cast<unsigned>(location.size) : 0;
}

void baseFlush(void*, void* file) {
    if (file) asFile(file)->flush();
}

bool baseFileExists(void*, const char* name, const char* pathId) {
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

bool mainConnect(void*, void* /*factory*/) { return true; }
void mainDisconnect(void*) {}

void* mainQueryInterface(void*, const char* name) {
    if (!name) return nullptr;
    if (equalsNoCase(name, kMainInterfaceName)) return &g_object;
    if (equalsNoCase(name, kBaseInterfaceName)) return &g_object.baseVtable;
    return nullptr;
}

constexpr int kInitOk = 1;   // INIT_OK of InitReturnVal_t

int mainInit(void*) { return kInitOk; }

void mainShutdown(void*) { state().async.finishAll(INT_MIN); }

bool mainIsSteam(void*) { return false; }

void mainAddSearchPath(void*, const char* path, const char* pathId, int addType) {
    if (path) fileSystem().searchPaths().add(path, pathId ? pathId : "", static_cast<AddType>(addType));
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
    if (resolvedName) {
        // The caller would free the returned name with an allocator we do not share; refuse instead of guessing.
        static std::atomic<bool> reported;
        if (!reported.exchange(true)) report("filesystem: OpenEx with ppszResolvedFilename is not implemented in this build\n");
        *resolvedName = nullptr;
        return nullptr;
    }
    return baseOpen(nullptr, name, options, pathId);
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

// The only asynchronous writes would come from AsyncWrite and AsyncAppend, which are not implemented.
void mainAsyncFinishAllWrites(void*) {}

int mainAsyncFinish(void*, AsyncJob* job, bool wait) { return static_cast<int>(AsyncEngine::finish(job, wait)); }

int mainAsyncGetResult(void*, AsyncJob* job, void** data, int* size) {
    return static_cast<int>(AsyncEngine::getResult(job, data, size));
}

int mainAsyncAbort(void*, AsyncJob* job) { return static_cast<int>(AsyncEngine::abort(job)); }
int mainAsyncStatus(void*, AsyncJob* job) { return static_cast<int>(AsyncEngine::status(job)); }
void mainAsyncAddRef(void*, AsyncJob* job) { job->addRef(); }
void mainAsyncRelease(void*, AsyncJob* job) { job->release(); }

// The stock DLL counts changes of the search paths in a plain integer and hands it out as it is.
std::atomic<int> g_generation{0};

int mainGenerationCounterIncrement(void*) { return ++g_generation; }
int mainGenerationCounterGet(void*) { return g_generation.load(); }

// AddVPKFile enters a VPK as a search path at the tail, with the path ID the caller names.
void mainAddVpkFile(void*, const char* path, const char* pathId) {
    if (path) fileSystem().searchPaths().add(path, pathId ? pathId : "", AddType::ToTail);
}

void mainSlot123(void*) {}

bool mainGetCurrentDirectory(void*, char* destination, int capacity) {
    if (capacity <= 0) return false;
    const DWORD length = GetCurrentDirectoryA(static_cast<DWORD>(capacity), destination);
    return length > 0 && length < static_cast<DWORD>(capacity);
}

bool mainIsFileImmediatelyAvailable(void*, const char* name, const char* pathId) {
    Location location;
    return name && fileSystem().locateFile(name, pathId, kFilterNone, location);
}

template <class Function>
void setSlot(void** table, int slot, Function function) {
    table[slot] = reinterpret_cast<void*>(function);
}

void buildVtables() {
    fillUnimplementedMain(std::make_integer_sequence<int, kMainSlotCount>());
    fillUnimplementedBase(std::make_integer_sequence<int, kBaseSlotCount>());
    buildSubsystems(std::make_integer_sequence<int, static_cast<int>(std::size(kSubsystems))>());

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
    setSlot(main, slot::GetAddonSystem, &mainGetSubsystem<0>);
    setSlot(main, slot::GetGamemodeSystem, &mainGetSubsystem<1>);
    setSlot(main, slot::GetGameDepotSystem, &mainGetSubsystem<2>);
    setSlot(main, slot::GetLegacyAddons, &mainGetSubsystem<3>);
    setSlot(main, slot::GetLanguage, &mainGetSubsystem<4>);
    setSlot(main, slot::GenerationCounterIncrement, &mainGenerationCounterIncrement);
    setSlot(main, slot::GenerationCounterGet, &mainGenerationCounterGet);
    setSlot(main, slot::AddVPKFile, &mainAddVpkFile);
    setSlot(main, slot::Slot123, &mainSlot123);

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
        report("filesystem: CreateInterface(%s): this build serves only %s and %s\n", name ? name : "null", kMainInterfaceName, kBaseInterfaceName);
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
