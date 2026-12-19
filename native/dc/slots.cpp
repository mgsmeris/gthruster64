#include "gmod/imdlcache_gmod.h"

#include <iterator>

namespace g64dc {
namespace {

constexpr const char* kAppSystemNames[] = {"Connect", "Disconnect", "QueryInterface", "Init", "Shutdown"};

constexpr const char* kMdlNames[] = {
    "Connect", "Disconnect", "QueryInterface", "Init", "Shutdown", "SetCacheNotify", "FindMDL", "AddRef", "Release",
    "GetRef", "GetStudioHdr", "GetHardwareData", "GetVCollide(scale)", "GetVCollide", "GetAnimBlock", "GetVirtualModel",
    "GetAutoplayList", "GetVertexData", "TouchAllData", "SetUserData", "GetUserData", "IsErrorModel", "Flush(handle)",
    "Flush(flags)", "GetModelName", "GetVirtualModelFast", "BeginLock", "EndLock", "GetFrameUnlockCounterPtrOLD",
    "FinishPendingLoads", "GetVCollideEx", "GetVCollideSize", "GetAsyncLoad", "SetAsyncLoad", "BeginMapLoad",
    "EndMapLoad", "MarkAsLoaded", "InitPreloadData", "ShutdownPreloadData", "IsDataLoaded", "GetFrameUnlockCounterPtr",
    "LockStudioHdr", "UnlockStudioHdr", "PreloadModel", "ResetErrorModelStatus", "MarkFrame",
};

constexpr const char* kDataCacheNames[] = {
    "Connect", "Disconnect", "QueryInterface", "Init", "Shutdown", "SetSize", "SetOptions", "SetSectionLimits",
    "GetStatus", "AddSection", "RemoveSection", "FindSection", "Purge", "Flush", "OutputReport",
};

constexpr const char* kNotifyNames[] = {"OnDataLoaded", "OnDataUnloaded"};

static_assert(std::size(kMdlNames) == kMdlCacheSlotCount, "one name per MDLCache slot");
static_assert(std::size(kDataCacheNames) == kDataCacheSlotCount, "one name per VDataCache slot");
static_assert(std::size(kNotifyNames) == kNotifySlotCount, "one name per notify slot");

}   // namespace

const char* mdlSlotName(int slot) {
    return (slot >= 0 && slot < kMdlCacheSlotCount) ? kMdlNames[slot] : "?";
}

const char* studioSlotName(int slot) {
    if (slot >= 0 && slot < static_cast<int>(std::size(kAppSystemNames))) return kAppSystemNames[slot];
    if (slot == studio::VerifyHeaders) return "VerifyHeaders";
    if (slot == studio::CacheVertexData) return "CacheVertexData";
    return "?";
}

const char* dataCacheSlotName(int slot) {
    return (slot >= 0 && slot < kDataCacheSlotCount) ? kDataCacheNames[slot] : "?";
}

const char* notifySlotName(int slot) {
    return (slot >= 0 && slot < kNotifySlotCount) ? kNotifyNames[slot] : "?";
}

}   // namespace g64dc
