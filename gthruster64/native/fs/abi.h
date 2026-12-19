// The binary interface of GMod x64's filesystem_stdio.dll as the rest of the game sees it:
// slot numbers, plain data types that cross the interface, and the layout of CUtlBuffer.
// Everything here is checked against docs/gmod-filesystem.md and, for CUtlBuffer, against the
// stock DLL's own code (the section "CUtlBuffer layout" of that document).
//
// The SDK's filesystem.h is not included: it pulls in tier0 and tier1 and defines FileFindHandle_t
// as int, which is wrong for this build. The few types we need are small and are re-declared here.
#pragma once
#include <cstddef>
#include <cstdint>

namespace g64fs {

constexpr int kMainSlotCount = 144;   // VFileSystem022 (docs/gmod-filesystem.md 2.1 and 2.2)
constexpr int kBaseSlotCount = 17;    // VBaseFileSystem011 (2.4)

constexpr const char* kMainInterfaceName = "VFileSystem022";
constexpr const char* kBaseInterfaceName = "VBaseFileSystem011";
constexpr const char* kQueuedLoaderName = "QueuedLoaderVersion004";   // queued_loader.h
// Ours: the G64StreamResolver of this file system (stream/g64stream.h), for the modules that read through g64stream.dll.
constexpr const char* kStreamResolverName = "G64StreamResolver001";

// Main interface slot numbers: the slots this DLL implements, and the unimplemented ones that return an FSAsyncStatus_t.
namespace slot {
constexpr int Connect = 0, Disconnect = 1, QueryInterface = 2, Init = 3, Shutdown = 4, IsSteam = 5;
constexpr int AddSearchPath = 7, RemoveSearchPath = 8, RemoveAllSearchPaths = 9, RemoveSearchPaths = 10;
constexpr int MarkPathIDByRequestOnly = 11, RelativePathToFullPath = 12;
constexpr int IsDirectory = 18, EndOfFile = 22, ReadLine = 23;
constexpr int FindFirst = 27, FindNext = 28, FindIsDirectory = 29, FindClose = 30, FindFirstEx = 31;
constexpr int GetLocalPath = 32, FullPathToRelativePath = 33;
constexpr int AsyncReadMultiple = 37, AsyncFinishAll = 40, AsyncFinishAllWrites = 41;
constexpr int AsyncFinish = 49, AsyncGetResult = 50, AsyncAbort = 51, AsyncStatus = 52;
constexpr int AsyncAddRef = 54, AsyncRelease = 55;
constexpr int OpenEx = 69, ReadEx = 70, AsyncReadMultipleCreditAlloc = 81;
constexpr int ReadToBuffer = 83, AllocOptimalReadBuffer = 85, FreeOptimalReadBuffer = 86;
constexpr int FullPathToRelativePathEx = 89;
constexpr int CurrentDirectory = 34, IsFileImmediatelyAvailable = 60;
constexpr int GetAddonSystem = 114, GetGamemodeSystem = 115, GetGameDepotSystem = 116, GetLegacyAddons = 117, GetLanguage = 118;
constexpr int GenerationCounterIncrement = 119, GenerationCounterGet = 120, AddVPKFile = 121, Slot123 = 123;

constexpr int AsyncAppend = 38, AsyncAppendFile = 39, AsyncFlush = 42, AsyncSuspend = 43, AsyncResume = 44;
constexpr int AsyncAddFetcher = 45, AsyncRemoveFetcher = 46, AsyncBeginRead = 47, AsyncEndRead = 48;
constexpr int AsyncSetPriority = 53, AsyncWrite = 79, AsyncWriteFile = 80;

constexpr int MountSteamContent = 6, GetSearchPath = 13, RemoveFile = 15, RenameFile = 16, CreateDirHierarchy = 17;
constexpr int FileTimeToString = 19, SetBufferSize = 20, IsOk = 21, FPrintf = 24, LoadModule = 25, UnloadModule = 26;
constexpr int FindOrAddFileName = 35, String = 36;
constexpr int WaitForResources = 56, GetWaitForResourcesProgress = 57, CancelWaitForResources = 58, HintResourceNeed = 59;
constexpr int GetFilesystemStatistics = 68;
constexpr int GetLocalCopy = 61, PrintOpenedFiles = 62, SetWarningFunc = 64, SetWarningLevel = 65, AddLoggingFunc = 66, RemoveLoggingFunc = 67;
constexpr int ReadFileEx = 71, FindFileName = 72, SetupPreloadData = 73, DiscardPreloadData = 74;
constexpr int GetFileTypeForFullPath = 82, GetOptimalIOConstraints = 84, BeginMapAccess = 87, EndMapAccess = 88;
constexpr int GetPathIndex = 90, GetPathTime = 91, GetDVDMode = 92, EnableWhitelistFileTracking = 93, CacheFileCRCs = 96;
constexpr int GetWhitelistSpewFlags = 99, SetWhitelistSpewFlags = 100, InstallDirtyDiskReportFunc = 101;
constexpr int CreateFileCache = 102, AddFilesToFileCache = 103, IsFileCacheFileLoaded = 104, IsFileCacheLoaded = 105, DestroyFileCache = 106;
constexpr int RegisterFileWhitelist = 94, RegisterMemoryFile = 107, UnregisterMemoryFile = 108, NotifyFileUnloaded = 111;
constexpr int LoadCompiledKeyValues = 75, LoadKeyValuesInto = 76, LoadKeyValuesNew = 77, ExtractRootKeyName = 78;
constexpr int RemoveSearchPathsByStoreId = 112, SetGlobal113 = 113, BuildSearchPaths = 122, FixUpPath = 124;
constexpr int StdioFirst = 125, StdioLast = 143;
}   // namespace slot

// Base interface slot numbers.
namespace baseslot {
constexpr int Read = 0, Write = 1, Open = 2, Close = 3, Seek = 4, Tell = 5, SizeByName = 6, SizeByHandle = 7;
constexpr int Flush = 8, Precache = 9, FileExists = 10, IsFileWritable = 11, SetFileWritable = 12, GetFileTime = 13, ReadFile = 14, WriteFile = 15;
}   // namespace baseslot

// GMod x64: FileFindHandle_t is 8 bytes (the stock FindFirst stores 64 bits through the pointer).
using FindHandle = int64_t;
constexpr FindHandle kInvalidFindHandle = -1;

enum class SeekOrigin : int { Head = 0, Current = 1, Tail = 2 };

// The `addType` argument of AddSearchPath (stock DLL, node creation at 1EB00): bit 0 selects the tail, bit 8 marks the entry as one
// the addon layer is asked after a failed loose open, and the remaining bits shifted down by one are the priority (0 reads as 1).
// The list is kept sorted by priority: a head entry goes before the first entry of an equal or higher priority, a tail entry
// before the first entry of a higher priority.
enum class AddType : int { ToHead = 0, ToTail = 1 };
constexpr int kAddTypeTail = 1;
constexpr int kAddTypeAddonFallback = 0x100;

enum PathType : unsigned { kPathNormal = 0, kPathPackFile = 1, kPathMapPackFile = 2 };

enum PathFilter : int { kFilterNone = 0, kFilterCullPack = 1, kFilterCullNonPack = 2 };

enum class AsyncStatus : int {
    NotMine = -8,
    RetryLater = -7,
    Alignment = -6,
    Failure = -5,
    Reading = -4,
    NoMemory = -3,
    UnknownId = -2,
    FileOpen = -1,
    Ok = 0,
    Pending = 1,
    InProgress = 2,
    Aborted = 3,
    Unserviced = 4,
};

enum AsyncFlag : unsigned {
    kAsyncAllocNoFree = 1u << 0,   // the filesystem allocates the buffer, the caller frees it (FreeOptimalReadBuffer)
    kAsyncFreeDataPtr = 1u << 1,   // free the buffer after the callback
    kAsyncSync = 1u << 2,          // finish before AsyncReadMultiple returns
    kAsyncNullTerminate = 1u << 3, // one more byte, set to zero
};

struct FileAsyncRequest;
using AsyncCallback = void (*)(const FileAsyncRequest& request, int bytesRead, AsyncStatus status);
using AllocFunc = void* (*)(const char* fileName, unsigned bytes);

// FileAsyncRequest_t of the SDK.
struct FileAsyncRequest {
    const char* fileName;
    void* data;
    int offset;
    int bytes;              // -1: existence test, 0: whole file
    AsyncCallback callback;
    void* context;
    int priority;
    unsigned flags;
    const char* pathId;
    void* specificFile;     // FSAsyncFile_t hint, ignored
    AllocFunc alloc;
};
static_assert(sizeof(FileAsyncRequest) == 72, "FileAsyncRequest_t layout");

// CUtlBuffer as the stock DLL reads and writes it (x64). The offsets were read from the stock code:
// ReadToBuffer 21630, AddNullTerminator 64A00, SeekPut 65AB0, SeekGet 65A50, SetExternalBuffer 65B40.
// The two function pointers are C++ member function pointers of a class with no virtual functions,
// which MSVC stores as the plain code address; they are called with the buffer as `this`.
struct UtlBuffer {
    using OverflowFunc = bool (*)(UtlBuffer* self, int size);

    enum Flags : unsigned char { kText = 0x1, kExternalGrowable = 0x2, kContainsCrlf = 0x4, kReadOnly = 0x8 };
    enum Errors : unsigned char { kPutOverflow = 0x1, kGetOverflow = 0x2 };

    unsigned char* memory;      // +0x00 CUtlMemory::m_pMemory
    int allocationCount;        // +0x08
    int growSize;               // +0x0C, negative: external memory that is not grown by the memory object
    int get;                    // +0x10
    int put;                    // +0x14
    unsigned char error;        // +0x18
    unsigned char flags;        // +0x19
    unsigned char reserved[2];
    int tabCount;               // +0x1C
    int maxPut;                 // +0x20, -1 until the first put
    int offset;                 // +0x24
    OverflowFunc getOverflow;   // +0x28
    OverflowFunc putOverflow;   // +0x30, called with a negative size by SeekPut and with 1 by AddNullTerminator
    unsigned int byteswap;      // +0x38 CByteswap
    unsigned int padding;

    bool isText() const { return (flags & kText) != 0; }
    bool containsCrlf() const { return (flags & kContainsCrlf) != 0; }
    // WriteFile and ReadFile open a text buffer in text mode unless it holds CRLF already.
    bool translatesLineEnds() const { return isText() && !containsCrlf(); }
    bool isGrowable() const { return growSize >= 0 || (flags & kExternalGrowable) != 0; }
    int capacityFromPut() const { return allocationCount - (put - offset); }
};
static_assert(sizeof(UtlBuffer) == 64, "CUtlBuffer size");
static_assert(offsetof(UtlBuffer, get) == 0x10 && offsetof(UtlBuffer, put) == 0x14 &&
              offsetof(UtlBuffer, flags) == 0x19 && offsetof(UtlBuffer, maxPut) == 0x20 &&
              offsetof(UtlBuffer, offset) == 0x24 && offsetof(UtlBuffer, getOverflow) == 0x28 &&
              offsetof(UtlBuffer, putOverflow) == 0x30, "CUtlBuffer layout");

}   // namespace g64fs
