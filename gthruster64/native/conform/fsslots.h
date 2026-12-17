// Slot numbers of GMod x64 filesystem_stdio.dll (docs/gmod-filesystem.md, section 2), the
// calling helper, and the layout of CUtlBuffer as the covered slots see it.
// The slot numbers are those of the stock binary, not of the SDK header where they differ
// (main slot 112 is not GetCaseCorrectFullPath_Ptr; slots 112-143 are not in IFileSystem).
#pragma once
#include <cstdint>
#include <cstddef>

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

// Layout of the SDK's CUtlBuffer on x64 (tier1/utlbuffer.h, utlmemory.h, byteswap.h). The covered slots
// ReadFile/WriteFile receive a reference to one; we only touch the fields below, so the contents
// can be recorded and rebuilt without linking tier0. Not verified against GMod's own build of the class
// (static_assert only checks our reading of the SDK).
struct UtlBuf {
    unsigned char* mem;     // CUtlMemory::m_pMemory
    int  alloc;             // m_nAllocationCount
    int  grow;              // m_nGrowSize (-1 = external memory, never grown)
    int  get, put;
    unsigned char error, flags, reserved, pad0;
    int  tab, maxPut, offset;
    void* getFn[1];         // member function pointers (8 bytes each on single inheritance)
    void* putFn[1];
    unsigned int byteswap;
    unsigned int pad1;
    int tellMaxPut() const { return put > maxPut ? put : maxPut; }
};
static_assert(sizeof(UtlBuf) == 64, "UtlBuf size");
static_assert(offsetof(UtlBuf, get) == 16 && offsetof(UtlBuf, flags) == 25 && offsetof(UtlBuf, tab) == 28 &&
              offsetof(UtlBuf, getFn) == 40, "UtlBuf layout");

} // namespace conform
