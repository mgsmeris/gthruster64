#include "slots.h"

#include "abi.h"

#include <iterator>

namespace g64fs {
namespace {

// docs/gmod-filesystem.md 2.1 (slots 0-111, SDK order) and 2.2 (112-143, GMod's own).
constexpr const char* kMainSlotNames[] = {
    "Connect", "Disconnect", "QueryInterface", "Init", "Shutdown", "IsSteam", "MountSteamContent", "AddSearchPath",
    "RemoveSearchPath", "RemoveAllSearchPaths", "RemoveSearchPaths", "MarkPathIDByRequestOnly", "RelativePathToFullPath",
    "GetSearchPath", "AddPackFile", "RemoveFile", "RenameFile", "CreateDirHierarchy", "IsDirectory", "FileTimeToString",
    "SetBufferSize", "IsOk", "EndOfFile", "ReadLine", "FPrintf", "LoadModule", "UnloadModule", "FindFirst", "FindNext",
    "FindIsDirectory", "FindClose", "FindFirstEx", "GetLocalPath", "FullPathToRelativePath", "GetCurrentDirectory",
    "FindOrAddFileName", "String", "AsyncReadMultiple", "AsyncAppend", "AsyncAppendFile", "AsyncFinishAll",
    "AsyncFinishAllWrites", "AsyncFlush", "AsyncSuspend", "AsyncResume", "AsyncAddFetcher", "AsyncRemoveFetcher",
    "AsyncBeginRead", "AsyncEndRead", "AsyncFinish", "AsyncGetResult", "AsyncAbort", "AsyncStatus", "AsyncSetPriority",
    "AsyncAddRef", "AsyncRelease", "WaitForResources", "GetWaitForResourcesProgress", "CancelWaitForResources",
    "HintResourceNeed", "IsFileImmediatelyAvailable", "GetLocalCopy", "PrintOpenedFiles", "PrintSearchPaths",
    "SetWarningFunc", "SetWarningLevel", "AddLoggingFunc", "RemoveLoggingFunc", "GetFilesystemStatistics", "OpenEx",
    "ReadEx", "ReadFileEx", "FindFileName", "SetupPreloadData", "DiscardPreloadData", "LoadCompiledKeyValues",
    "LoadKeyValues(bool)", "LoadKeyValues(ptr)", "ExtractRootKeyName", "AsyncWrite", "AsyncWriteFile",
    "AsyncReadMultipleCreditAlloc", "GetFileTypeForFullPath", "ReadToBuffer", "GetOptimalIOConstraints",
    "AllocOptimalReadBuffer", "FreeOptimalReadBuffer", "BeginMapAccess", "EndMapAccess", "FullPathToRelativePathEx",
    "GetPathIndex", "GetPathTime", "GetDVDMode", "EnableWhitelistFileTracking", "RegisterFileWhitelist",
    "MarkAllCRCsUnverified", "CacheFileCRCs", "CheckCachedFileHash", "GetUnverifiedFileHashes",
    "GetWhitelistSpewFlags", "SetWhitelistSpewFlags", "InstallDirtyDiskReportFunc", "CreateFileCache",
    "AddFilesToFileCache", "IsFileCacheFileLoaded", "IsFileCacheLoaded", "DestroyFileCache", "RegisterMemoryFile",
    "UnregisterMemoryFile", "CacheAllVPKFileHashes", "CheckVPKFileHash", "NotifyFileUnloaded",
    "RemoveSearchPathsByStoreId", "SetGlobal113", "GetAddonSystem", "GetGamemodeSystem", "GetGameDepotSystem",
    "GetLegacyAddons", "GetLanguage", "GenerationCounterIncrement", "GenerationCounterGet", "AddVPKFile",
    "BuildSearchPaths", "Slot123", "FixUpPath", "FS_fopen", "FS_setbufsize", "FS_fclose", "FS_fseek", "FS_ftell",
    "FS_feof", "FS_fread", "FS_fwrite", "FS_setmode", "FS_vfprintf", "FS_ferror", "FS_fflush", "FS_fgets", "FS_stat",
    "FS_chmod", "FS_FindFirstFile", "FS_FindNextFile", "FS_FindClose", "FS_SectorSize",
};

constexpr const char* kBaseSlotNames[] = {
    "Read", "Write", "Open", "Close", "Seek", "Tell", "Size(name)", "Size(handle)", "Flush", "Precache", "FileExists",
    "IsFileWritable", "SetFileWritable", "GetFileTime", "ReadFile", "WriteFile", "UnzipFile",
};

static_assert(std::size(kMainSlotNames) == kMainSlotCount && std::size(kBaseSlotNames) == kBaseSlotCount, "one name per slot");

}   // namespace

const char* mainSlotName(int slot) {
    return (slot >= 0 && slot < kMainSlotCount) ? kMainSlotNames[slot] : "?";
}

const char* baseSlotName(int slot) {
    return (slot >= 0 && slot < kBaseSlotCount) ? kBaseSlotNames[slot] : "?";
}

int64_t mainSlotFailureValue(int index) {
    switch (index) {
    case slot::AsyncAppend:
    case slot::AsyncAppendFile:
    case slot::AsyncFlush:
    case slot::AsyncBeginRead:
    case slot::AsyncEndRead:
    case slot::AsyncSetPriority:
    case slot::AsyncWrite:
    case slot::AsyncWriteFile:
        return static_cast<int64_t>(AsyncStatus::Failure);
    default:
        return 0;
    }
}

}   // namespace g64fs
