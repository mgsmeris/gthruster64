// Slot numbers of GMod x64 filesystem_stdio.dll (docs/gmod-filesystem.md, section 2), the
// calling helper, and the layout of CUtlBuffer as the covered slots see it.
// The slot numbers are those of the stock binary, not of the SDK header where they differ
// (main slot 112 is not GetCaseCorrectFullPath_Ptr; slots 112-143 are not in IFileSystem).
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace conform {

constexpr int MAIN_SLOTS = 144;   // VFileSystem022
constexpr int BASE_SLOTS = 17;    // VBaseFileSystem011
constexpr int IFACE_MAIN = 0;
constexpr int IFACE_BASE = 1;
constexpr uint16_t CODE_BASE = 0x100;   // bit that marks a base-interface slot in a record code
constexpr int kUtlMemoryExternal = -1;   // CUtlMemory::EXTERNAL_BUFFER_MARKER
constexpr int kUtlMaxPutUnset = -1;      // CUtlBuffer::m_nMaxPut before any put
// FileFindHandle_t is 8 bytes in GMod x64: the stock FindFirst stores a 64-bit value through the pointer (the SDK's int overflows
// the caller's variable and crashes the next call), and FindIsDirectory (slot 29) reads through the handle.
using FindHandle = int64_t;
constexpr FindHandle kInvalidFindHandle = -1;

// Main interface, covered slots
enum MainSlot {
    M_Connect = 0, M_Disconnect = 1, M_QueryInterface = 2, M_Init = 3, M_Shutdown = 4, M_IsSteam = 5,
    M_AddSearchPath = 7, M_RemoveSearchPath = 8, M_RelativePathToFullPath = 12,
    M_IsDirectory = 18, M_EndOfFile = 22, M_ReadLine = 23,
    M_FindFirst = 27, M_FindNext = 28, M_FindIsDirectory = 29, M_FindClose = 30, M_FindFirstEx = 31,
    M_GetLocalPath = 32, M_FullPathToRelativePath = 33,
    M_OpenEx = 69, M_ReadEx = 70, M_ReadFileEx = 71,
    M_FullPathToRelativePathEx = 89,
};
// Base interface, covered slots
enum BaseSlot {
    B_Read = 0, B_Write = 1, B_Open = 2, B_Close = 3, B_Seek = 4, B_Tell = 5,
    B_SizeName = 6, B_SizeHandle = 7, B_Flush = 8, B_Precache = 9, B_FileExists = 10,
    B_IsFileWritable = 11, B_SetFileWritable = 12, B_GetFileTime = 13,
    B_ReadFile = 14, B_WriteFile = 15, B_UnzipFile = 16,
};

inline const char* mainSlotName(int s) {
    static const char* const n[] = {
        "Connect","Disconnect","QueryInterface","Init","Shutdown","IsSteam","MountSteamContent","AddSearchPath",
        "RemoveSearchPath","RemoveAllSearchPaths","RemoveSearchPaths","MarkPathIDByRequestOnly","RelativePathToFullPath",
        "GetSearchPath","AddPackFile","RemoveFile","RenameFile","CreateDirHierarchy","IsDirectory","FileTimeToString",
        "SetBufferSize","IsOk","EndOfFile","ReadLine","FPrintf","LoadModule","UnloadModule","FindFirst","FindNext",
        "FindIsDirectory","FindClose","FindFirstEx","GetLocalPath","FullPathToRelativePath","GetCurrentDirectory",
        "FindOrAddFileName","String","AsyncReadMultiple","AsyncAppend","AsyncAppendFile","AsyncFinishAll",
        "AsyncFinishAllWrites","AsyncFlush","AsyncSuspend","AsyncResume","AsyncAddFetcher","AsyncRemoveFetcher",
        "AsyncBeginRead","AsyncEndRead","AsyncFinish","AsyncGetResult","AsyncAbort","AsyncStatus","AsyncSetPriority",
        "AsyncAddRef","AsyncRelease","WaitForResources","GetWaitForResourcesProgress","CancelWaitForResources",
        "HintResourceNeed","IsFileImmediatelyAvailable","GetLocalCopy","PrintOpenedFiles","PrintSearchPaths",
        "SetWarningFunc","SetWarningLevel","AddLoggingFunc","RemoveLoggingFunc","GetFilesystemStatistics","OpenEx",
        "ReadEx","ReadFileEx","FindFileName","SetupPreloadData","DiscardPreloadData","LoadCompiledKeyValues",
        "LoadKeyValues(bool)","LoadKeyValues(ptr)","ExtractRootKeyName","AsyncWrite","AsyncWriteFile",
        "AsyncReadMultipleCreditAlloc","GetFileTypeForFullPath","ReadToBuffer","GetOptimalIOConstraints",
        "AllocOptimalReadBuffer","FreeOptimalReadBuffer","BeginMapAccess","EndMapAccess","FullPathToRelativePathEx",
        "GetPathIndex","GetPathTime","GetDVDMode","EnableWhitelistFileTracking","RegisterFileWhitelist",
        "MarkAllCRCsUnverified","CacheFileCRCs","CheckCachedFileHash","GetUnverifiedFileHashes",
        "GetWhitelistSpewFlags","SetWhitelistSpewFlags","InstallDirtyDiskReportFunc","CreateFileCache",
        "AddFilesToFileCache","IsFileCacheFileLoaded","IsFileCacheLoaded","DestroyFileCache","RegisterMemoryFile",
        "UnregisterMemoryFile","CacheAllVPKFileHashes","CheckVPKFileHash","NotifyFileUnloaded",
        // 112..143: CBaseFileSystem virtuals after IFileSystem (gmod-filesystem.md 2.2)
        "RemoveSearchPathsByStoreId","SetGlobal113","GetAddonSystem","GetGamemodeSystem","GetGameDepotSystem",
        "GetLegacyAddons","GetLanguage","GenCounterInc","GenCounterGet","AddVPKFile","BuildSearchPaths","Slot123Nop",
        "FixUpPath","FS_fopen","FS_setbufsize","FS_fclose","FS_fseek","FS_ftell","FS_feof","FS_fread","FS_fwrite",
        "FS_setmode","FS_vfprintf","FS_ferror","FS_fflush","FS_fgets","FS_stat","FS_chmod","FS_FindFirstFile",
        "FS_FindNextFile","FS_FindClose","Slot143SectorSize",
    };
    static_assert(sizeof n / sizeof n[0] == MAIN_SLOTS, "one name per main slot");
    return (s >= 0 && s < MAIN_SLOTS) ? n[s] : "?";
}
inline const char* baseSlotName(int s) {
    static const char* const n[] = {
        "Read","Write","Open","Close","Seek","Tell","Size(name)","Size(handle)","Flush","Precache","FileExists",
        "IsFileWritable","SetFileWritable","GetFileTime","ReadFile","WriteFile","UnzipFile" };
    static_assert(sizeof n / sizeof n[0] == BASE_SLOTS, "one name per base slot");
    return (s >= 0 && s < BASE_SLOTS) ? n[s] : "?";
}
inline const char* codeName(uint16_t code) {
    return (code & CODE_BASE) ? baseSlotName(code & 0xFF) : mainSlotName(code & 0xFF);
}

// A byte count reported by a call, limited to the buffer it describes.
inline int clampLength(int length, int limit) { return length < 0 ? 0 : (length > limit ? limit : length); }

// Call slot `slot` of the COM-style object `obj` (vptr at offset 0). Windows x64 has one convention,
// so a member function with `this` first is a plain function with the object as first argument.
template <class R, class... A>
inline R vcall(void* obj, int slot, A... a) {
    using F = R (*)(void*, A...);
    return reinterpret_cast<F>((*reinterpret_cast<void***>(obj))[slot])(obj, a...);
}

// CUtlBuffer as GMod x64 lays it out, 64 bytes (docs/gmod-filesystem.md, section 6; checked in the stock disassembly).
// The covered slots ReadFile/WriteFile receive a reference to one. We touch only the fields below, so the contents can
// be recorded and rebuilt without linking tier0. The stock code calls both overflow functions unconditionally, so a
// buffer handed to it needs real ones: UtlBufHost below provides them.
struct UtlBuf {
    // CUtlBuffer's overflow member functions are non-virtual, which MSVC stores as the plain code address and
    // calls with the buffer as `this`. `size` is the number of bytes wanted at the put position, or a
    // negative value from SeekPut, which announces its target as -newPut - 1.
    using OverflowFunc = bool (*)(UtlBuf* self, int size);

    enum Flags : unsigned char { kText = 0x1, kExternalGrowable = 0x2, kContainsCrlf = 0x4, kReadOnly = 0x8 };
    enum Errors : unsigned char { kPutOverflow = 0x1, kGetOverflow = 0x2 };

    unsigned char* mem;          // +0x00 CUtlMemory::m_pMemory
    int alloc;                   // +0x08 m_nAllocationCount
    int grow;                    // +0x0C m_nGrowSize (negative: external memory, not grown by the memory object)
    int get;                     // +0x10
    int put;                     // +0x14
    unsigned char error;         // +0x18
    unsigned char flags;         // +0x19
    unsigned char reserved[2];   // +0x1A
    int tab;                     // +0x1C
    int maxPut;                  // +0x20, kUtlMaxPutUnset until the first put
    int offset;                  // +0x24
    OverflowFunc getOverflow;    // +0x28
    OverflowFunc putOverflow;    // +0x30
    unsigned int byteswap;       // +0x38 CByteswap
    unsigned int padding;        // +0x3C

    int tellMaxPut() const { return put > maxPut ? put : maxPut; }
    bool isGrowable() const { return grow >= 0 || (flags & kExternalGrowable) != 0; }
};
static_assert(sizeof(UtlBuf) == 64, "CUtlBuffer size");
static_assert(offsetof(UtlBuf, mem) == 0x00 && offsetof(UtlBuf, alloc) == 0x08 && offsetof(UtlBuf, grow) == 0x0C &&
              offsetof(UtlBuf, get) == 0x10 && offsetof(UtlBuf, put) == 0x14 && offsetof(UtlBuf, error) == 0x18 &&
              offsetof(UtlBuf, flags) == 0x19 && offsetof(UtlBuf, tab) == 0x1C && offsetof(UtlBuf, maxPut) == 0x20 &&
              offsetof(UtlBuf, offset) == 0x24 && offsetof(UtlBuf, getOverflow) == 0x28 &&
              offsetof(UtlBuf, putOverflow) == 0x30 && offsetof(UtlBuf, byteswap) == 0x38, "CUtlBuffer layout");

// A buffer over memory the harness owns, with the overflow functions of the SDK's CUtlBuffer (tier1/utlbuffer.cpp):
// putting past the end grows a growable buffer and fails on a fixed one; the get overflow always fails.
// Growing moves the contents into storage owned here; a block the called code allocated for itself
// (the stock DLL's EnsureCapacity does) is left to that code, so the harness never frees what it did not allocate.
// The object must outlive the calls that use it and is not copied: the DLL under test holds its address.
class UtlBufHost : public UtlBuf {
public:
    // `contents` are the first bytes of the buffer; put and get stay at 0 for the caller to set.
    UtlBufHost(unsigned char bufferFlags, std::string_view contents, bool growable)
        : UtlBuf{}, storage_(contents.begin(), contents.end()) {
        mem = storage_.data();
        alloc = static_cast<int>(storage_.size());
        grow = kUtlMemoryExternal;
        maxPut = kUtlMaxPutUnset;
        flags = static_cast<unsigned char>(bufferFlags | (growable ? kExternalGrowable : 0));
        getOverflow = &getOverflowFail;
        putOverflow = &growForPut;
    }
    UtlBufHost(const UtlBufHost&) = delete;
    UtlBufHost& operator=(const UtlBufHost&) = delete;

private:
    static bool getOverflowFail(UtlBuf*, int) { return false; }

    // CUtlBuffer::PutOverflow: room for `size` bytes at the put position.
    static bool growForPut(UtlBuf* self, int size) {
        if (!self->isGrowable()) return false;
        const int64_t needed = static_cast<int64_t>(self->put) - self->offset + size;
        if (self->alloc >= needed) return true;
        int64_t capacity = self->alloc > 0 ? self->alloc : 1;
        while (capacity < needed) capacity *= 2;
        if (capacity > INT32_MAX) return false;
        auto& host = *static_cast<UtlBufHost*>(self);
        std::vector<unsigned char> grown(static_cast<size_t>(capacity));
        if (self->mem && self->alloc > 0) std::memcpy(grown.data(), self->mem, static_cast<size_t>(self->alloc));
        host.storage_ = std::move(grown);
        self->mem = host.storage_.data();
        self->alloc = static_cast<int>(capacity);
        self->grow = 0;   // the memory is no longer external
        return true;
    }

    std::vector<unsigned char> storage_;
};

} // namespace conform
