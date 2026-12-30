// The binary interface of GMod x64's datacache.dll as the rest of the game sees it: slot numbers, names and
// the plain types that cross the three interfaces. Checked against docs/gmod-datacache.md section 2 (vtable
// layouts read from the stock DLL) and against the SDK's imdlcache.h, idatacache.h and istudiorender.h; where
// they differ the stock DLL is right: the 46th MDLCache slot (12, a float GetVCollide) is GMod's own, and
// MSVC lays out the two Flush overloads in reverse declaration order.
//
// The SDK headers are not included: they pull in tier0 and tier1 and describe 32-bit pointers in places.
#pragma once
#include <cstddef>
#include <cstdint>

namespace g64dc {

constexpr const char* kMdlCacheName = "MDLCache004";
constexpr const char* kStudioDataCacheName = "VStudioDataCache005";
constexpr const char* kDataCacheName = "VDataCache003";
constexpr const char* kExtensionName = "G64DataCache003";   // ours: file sizes and load states for our studio renderer, statistics

constexpr int kMdlCacheSlotCount = 46;
constexpr int kStudioDataCacheSlotCount = 7;
constexpr int kDataCacheSlotCount = 15;
constexpr int kNotifySlotCount = 2;        // IMDLCacheNotify, implemented by the engine
constexpr int kCacheClientSlotCount = 2;   // IDataCacheClient, implemented by MDLCache for its three sections

using MdlHandle = uint16_t;
constexpr MdlHandle kInvalidMdlHandle = 0xFFFF;

// MDLCacheDataType_t
enum class DataType : int {
    StudioHdr = 0,
    StudioHwData = 1,
    VCollide = 2,
    AnimBlock = 3,
    VirtualModel = 4,
    Vertexes = 5,
    DecodedAnimBlock = 6,
};
constexpr int kDataTypeCount = 7;

// MDLCacheFlush_t
enum FlushFlag : uint32_t {
    kFlushStudioHdr = 0x01,
    kFlushStudioHwData = 0x02,
    kFlushVCollide = 0x04,
    kFlushAnimBlock = 0x08,
    kFlushVirtualModel = 0x10,
    kFlushAutoplay = 0x20,
    kFlushVertexes = 0x40,
    kFlushIgnoreLock = 0x80000000u,
    kFlushAll = 0xFFFFFFFFu,
};

// IAppSystem slots 0-4 are the same in all three interfaces.
namespace appsystem {
constexpr int Connect = 0, Disconnect = 1, QueryInterface = 2, Init = 3, Shutdown = 4;
}

// MDLCache004: 46 slots (docs/gmod-datacache.md 2.2).
namespace mdl {
constexpr int Connect = 0, Disconnect = 1, QueryInterface = 2, Init = 3, Shutdown = 4;
constexpr int SetCacheNotify = 5, FindMDL = 6, AddRef = 7, Release = 8, GetRef = 9;
constexpr int GetStudioHdr = 10, GetHardwareData = 11;
constexpr int GetVCollideScaled = 12;   // GMod only: GetVCollide(handle, float scale)
constexpr int GetVCollide = 13, GetAnimBlock = 14, GetVirtualModel = 15, GetAutoplayList = 16, GetVertexData = 17;
constexpr int TouchAllData = 18, SetUserData = 19, GetUserData = 20, IsErrorModel = 21;
constexpr int FlushHandle = 22, FlushAll = 23;   // MSVC order: the overload taking a handle comes first
constexpr int GetModelName = 24, GetVirtualModelFast = 25, BeginLock = 26, EndLock = 27;
constexpr int GetFrameUnlockCounterPtrOld = 28, FinishPendingLoads = 29;
constexpr int GetVCollideEx = 30;   // (handle, bool synchronousLoad, float scale)
constexpr int GetVCollideSize = 31, GetAsyncLoad = 32, SetAsyncLoad = 33, BeginMapLoad = 34, EndMapLoad = 35;
constexpr int MarkAsLoaded = 36, InitPreloadData = 37, ShutdownPreloadData = 38, IsDataLoaded = 39;
constexpr int GetFrameUnlockCounterPtr = 40, LockStudioHdr = 41, UnlockStudioHdr = 42, PreloadModel = 43;
constexpr int ResetErrorModelStatus = 44, MarkFrame = 45;
}   // namespace mdl

// VStudioDataCache005: 7 slots (2.3).
namespace studio {
constexpr int VerifyHeaders = 5, CacheVertexData = 6;
}

// VDataCache003: 15 slots (2.1).
namespace datacache {
constexpr int SetSize = 5, SetOptions = 6, SetSectionLimits = 7, GetStatus = 8, AddSection = 9, RemoveSection = 10;
constexpr int FindSection = 11, Purge = 12, Flush = 13, OutputReport = 14;
}

// IDataCacheSection as its callers see it: a destructor, then the SDK's order (docs/gmod-datacache.md 2.5). The stock
// class has 34 slots; the last three are its own and nothing outside the DLL calls them.
namespace cachesection {
constexpr int GetSharedCache = 1, GetName = 2, SetLimits = 3, SetOptions = 4, GetStatus = 5, EnsureCapacity = 6;
constexpr int Add = 7, Find = 8, Remove = 9, IsPresent = 10, Lock = 11, Unlock = 12, Get = 13, GetNoTouch = 14;
constexpr int BeginFrameLocking = 15, IsFrameLocking = 16, FrameLock = 17, EndFrameLocking = 18;
constexpr int GetFrameUnlockCounterPtr = 19, GetLockCount = 20, BreakLock = 21, Touch = 22, Age = 23;
constexpr int Flush = 24, Purge = 25, OutputReport = 26, UpdateSize = 27, LockMutex = 28, UnlockMutex = 29, AddEx = 30;
constexpr int SlotCount = 34;
}   // namespace cachesection

namespace notify {
constexpr int OnDataLoaded = 0, OnDataUnloaded = 1;
}

namespace cacheclient {
constexpr int HandleCacheNotification = 0, GetItemName = 1;
}

// IDataCache's value types (idatacache.h; all 32-bit fields, no pointers).
struct DataCacheLimits {
    unsigned maxBytes, maxItems, minBytes, minItems;
};
struct DataCacheStatus {
    unsigned bytes, items, bytesLocked, itemsLocked, findRequests, findHits;
};
static_assert(sizeof(DataCacheLimits) == 16 && sizeof(DataCacheStatus) == 24, "layouts of idatacache.h");

// Slot names, for reports and traces.
const char* mdlSlotName(int slot);
const char* studioSlotName(int slot);
const char* dataCacheSlotName(int slot);
const char* notifySlotName(int slot);

}   // namespace g64dc
