// The scripted scene that is recorded from the stock datacache and replayed on everything else: the life cycle
// of the three objects, then every model of a list through every getter, then flushes. Every slot of the three
// interfaces is called at least once (dctest checks the coverage).
#pragma once
#include "host.h"
#include "shim.h"

namespace dctest {

// IDataCacheClient as a section's owner: it accepts every notification and names no item.
struct CacheClientTag { static constexpr const char* kName = "IDataCacheClient"; };

inline bool fakeHandleCacheNotification(void*, const void*) { return true; }
inline bool fakeGetItemName(void*, uintptr_t, const void*, char* dest, unsigned size) {
    if (size > 0) dest[0] = 0;
    return false;
}

class CacheClient {
public:
    CacheClient() {
        client_.set(g64dc::cacheclient::HandleCacheNotification, reinterpret_cast<void*>(&fakeHandleCacheNotification));
        client_.set(g64dc::cacheclient::GetItemName, reinterpret_cast<void*>(&fakeGetItemName));
    }
    void* object() { return client_.object(); }

private:
    FakeInterface<CacheClientTag> client_;
};

struct Targets {
    void* mdl;
    void* studio;
    void* dataCache;
    void* notify;       // what SetCacheNotify receives
    void* cacheClient;  // the owner of the scene's own section
};

inline bool g_traceScene = false;   // prints each step, to find where a crash happened

namespace scene {

using g64dc::MdlHandle;
using conform::vcall;
namespace mdl = g64dc::mdl;
namespace dc = g64dc::datacache;
namespace studio = g64dc::studio;
namespace app = g64dc::appsystem;

constexpr int kFirstAnimBlocks = 2;   // anim blocks fetched per model

// IAppSystem on all three objects, in the launcher's order.
inline bool startUp(const Targets& t, void* factory) {
    bool ok = true;
    for (void* object : {t.dataCache, t.mdl, t.studio}) ok = vcall<bool>(object, app::Connect, factory) && ok;
    for (void* object : {t.dataCache, t.mdl, t.studio}) ok = vcall<int>(object, app::Init) == 1 && ok;
    return ok;
}

inline void shutDown(const Targets& t) {
    for (void* object : {t.studio, t.mdl, t.dataCache}) vcall<void>(object, app::Shutdown);
    for (void* object : {t.studio, t.mdl, t.dataCache}) vcall<void>(object, app::Disconnect);
}

// One model through every getter. Returns its handle.
inline MdlHandle touchModel(const Targets& t, const char* name, uint64_t userToken) {
    if (g_traceScene) std::printf("    model %s\n", name);
    const MdlHandle h = vcall<MdlHandle>(t.mdl, mdl::FindMDL, name);
    vcall<int>(t.mdl, mdl::AddRef, h);
    vcall<int>(t.mdl, mdl::GetRef, h);
    const void* header = vcall<void*>(t.mdl, mdl::GetStudioHdr, h);
    vcall<const char*>(t.mdl, mdl::GetModelName, h);
    vcall<bool>(t.mdl, mdl::IsErrorModel, h);
    vcall<void>(t.mdl, mdl::SetUserData, h, reinterpret_cast<void*>(userToken));
    vcall<void*>(t.mdl, mdl::GetUserData, h);
    for (int type = 0; type < g64dc::kDataTypeCount; ++type) vcall<bool>(t.mdl, mdl::IsDataLoaded, h, type);

    vcall<void>(t.mdl, mdl::TouchAllData, h);
    vcall<void>(t.mdl, mdl::FinishPendingLoads);
    vcall<void*>(t.mdl, mdl::GetVertexData, h);
    vcall<void*>(t.mdl, mdl::GetHardwareData, h);
    vcall<void*>(t.mdl, mdl::GetVCollide, h);
    vcall<void*>(t.mdl, mdl::GetVCollideScaled, h, 1.0f);
    vcall<void*>(t.mdl, mdl::GetVCollideEx, h, true, 1.0f);
    vcall<void*>(t.mdl, mdl::GetVCollideEx, h, false, 1.0f);
    // Scaled sets (docs 10.4): a new scale builds a copy, a repeated one finds it, zero and negative scales mean the loaded set.
    vcall<void*>(t.mdl, mdl::GetVCollideEx, h, true, 2.0f);
    vcall<void*>(t.mdl, mdl::GetVCollideScaled, h, 0.5f);
    vcall<void*>(t.mdl, mdl::GetVCollideEx, h, true, 2.0f);
    vcall<void*>(t.mdl, mdl::GetVCollideEx, h, true, 0.0f);
    vcall<void*>(t.mdl, mdl::GetVCollideEx, h, true, -3.0f);
    int collisionSize = 0;
    vcall<bool>(t.mdl, mdl::GetVCollideSize, h, &collisionSize);

    const g64dc::ByteView view(header, header ? g64dc::hdr::Size : 0);
    const int blocks = view.i32(g64dc::hdr::NumAnimBlocks);
    for (int b = 0; b < blocks && b < kFirstAnimBlocks; ++b) vcall<void*>(t.mdl, mdl::GetAnimBlock, h, b);
    vcall<void*>(t.mdl, mdl::GetVirtualModel, h);
    if (header) vcall<void*>(t.mdl, mdl::GetVirtualModelFast, header, h);
    uint16_t* autoplay = nullptr;
    vcall<int>(t.mdl, mdl::GetAutoplayList, h, &autoplay);

    if (header) {
        vcall<bool>(t.studio, studio::VerifyHeaders, header);
        vcall<void*>(t.studio, studio::CacheVertexData, header);
    }
    vcall<void>(t.mdl, mdl::BeginLock);
    vcall<void*>(t.mdl, mdl::LockStudioHdr, h);
    vcall<void>(t.mdl, mdl::UnlockStudioHdr, h);
    vcall<void>(t.mdl, mdl::EndLock);
    vcall<bool>(t.mdl, mdl::PreloadModel, h);
    vcall<void>(t.mdl, mdl::MarkAsLoaded, h);
    vcall<void>(t.mdl, mdl::ResetErrorModelStatus, h);
    return h;
}

// Everything that is not about one model, then the flushes that unload what the models loaded.
inline void settings(const Targets& t) {
    vcall<void>(t.mdl, mdl::SetCacheNotify, t.notify);
    for (int type = 0; type < 6; ++type) {
        const bool before = vcall<bool>(t.mdl, mdl::GetAsyncLoad, type);
        vcall<bool>(t.mdl, mdl::SetAsyncLoad, type, before);
    }
    vcall<void>(t.mdl, mdl::InitPreloadData, false);
    vcall<void>(t.mdl, mdl::ShutdownPreloadData);
    vcall<int*>(t.mdl, mdl::GetFrameUnlockCounterPtrOld);
    for (int type = 0; type < g64dc::kDataTypeCount; ++type) vcall<int*>(t.mdl, mdl::GetFrameUnlockCounterPtr, type);
    vcall<void>(t.mdl, mdl::BeginMapLoad);
    vcall<void>(t.mdl, mdl::EndMapLoad);
    vcall<void>(t.mdl, mdl::MarkFrame);
    for (const char* name : {g64dc::kMdlCacheName, g64dc::kStudioDataCacheName, g64dc::kDataCacheName, "NoSuchInterface"})
        for (void* object : {t.mdl, t.studio, t.dataCache}) vcall<void*>(object, app::QueryInterface, name);
}

inline void dataCacheCalls(const Targets& t) {
    namespace dcs = g64dc;
    dcs::DataCacheStatus status = {};
    dcs::DataCacheLimits limits = {};
    // SetOptions is not called: the stock loop over the sections never tests its index and runs off the list.
    vcall<void>(t.dataCache, dc::SetSize, 64 << 20);
    if (g_traceScene) std::printf("      data cache step 2\n");
    vcall<void>(t.dataCache, dc::GetStatus, &status, &limits);
    if (g_traceScene) std::printf("      data cache step 3\n");
    vcall<void>(t.dataCache, dc::GetStatus, &status, static_cast<dcs::DataCacheLimits*>(nullptr));
    if (g_traceScene) std::printf("      data cache step 4\n");
    for (const char* section : {"ModelData", "ModelMesh", "AnimBlock", "NoSuchSection"}) vcall<void*>(t.dataCache, dc::FindSection, section);
    const dcs::DataCacheLimits testLimits = {1u << 20, 1000u, 0u, 0u};
    if (g_traceScene) std::printf("      data cache step 5\n");
    void* added = vcall<void*>(t.dataCache, dc::AddSection, t.cacheClient, "G64Scene", &testLimits, false);
    if (g_traceScene) std::printf("      data cache step 6\n");
    vcall<void*>(t.dataCache, dc::FindSection, "G64Scene");
    if (g_traceScene) std::printf("      data cache step 7\n");
    vcall<void>(t.dataCache, dc::SetSectionLimits, "G64Scene", &testLimits);
    (void)added;
    if (g_traceScene) std::printf("      data cache step 8\n");
    vcall<void>(t.dataCache, dc::RemoveSection, "G64Scene", false);
    if (g_traceScene) std::printf("      data cache step 9\n");
    vcall<void>(t.dataCache, dc::OutputReport, 0, "G64Scene");
    if (g_traceScene) std::printf("      data cache step 10\n");
    vcall<unsigned>(t.dataCache, dc::Purge, 0u);
    if (g_traceScene) std::printf("      data cache step 11\n");
    vcall<unsigned>(t.dataCache, dc::Flush, true, true);
}

inline void flushes(const Targets& t, const std::vector<MdlHandle>& handles) {
    for (size_t i = 0; i < handles.size(); i += 3) vcall<void>(t.mdl, mdl::FlushHandle, handles[i], static_cast<int>(g64dc::kFlushAll));
    vcall<void>(t.mdl, mdl::FlushAll, static_cast<int>(g64dc::kFlushAll));
    for (MdlHandle h : handles) vcall<int>(t.mdl, mdl::Release, h);
}

// The whole scene on `names`. `factory` is what Connect receives.
inline void run(const Targets& t, void* factory, const std::vector<std::string>& names) {
    if (g_traceScene) std::printf("    start up\n");
    startUp(t, factory);
    if (g_traceScene) std::printf("    settings\n");
    settings(t);
    std::vector<MdlHandle> handles;
    uint64_t token = 0x1000;
    for (const std::string& name : names) handles.push_back(touchModel(t, name.c_str(), token += 0x10));
    if (g_traceScene) std::printf("    data cache calls\n");
    dataCacheCalls(t);
    if (g_traceScene) std::printf("    flushes\n");
    flushes(t, handles);
    shutDown(t);
}

// The rules the stock DLL applies, one scene per question (docs/datacache-rewrite.md 10.4): which models have hardware
// data when the renderer refuses some, and which collision sets count as loaded, asked in two orders so a model that
// borrows an included model's set is met both before and after the included model.
inline void rules(const Targets& t, void* factory, const std::vector<std::string>& names) {
    startUp(t, factory);
    vcall<void>(t.mdl, mdl::SetCacheNotify, t.notify);
    std::vector<MdlHandle> handles;
    for (const std::string& name : names) handles.push_back(vcall<MdlHandle>(t.mdl, mdl::FindMDL, name.c_str()));
    const auto report = [&](MdlHandle h) {
        for (int type = 0; type < g64dc::kDataTypeCount; ++type) vcall<bool>(t.mdl, mdl::IsDataLoaded, h, type);
        int size = 0;
        vcall<bool>(t.mdl, mdl::GetVCollideSize, h, &size);
    };
    for (MdlHandle h : handles) {
        vcall<void*>(t.mdl, mdl::GetStudioHdr, h);
        vcall<void*>(t.mdl, mdl::GetHardwareData, h);
        vcall<void*>(t.mdl, mdl::GetVertexData, h);
        vcall<void>(t.mdl, mdl::FinishPendingLoads);
        report(h);
    }
    for (auto it = handles.rbegin(); it != handles.rend(); ++it) {   // collision of the last model first: its includes are met first
        vcall<void*>(t.mdl, mdl::GetVCollide, *it);
        vcall<void>(t.mdl, mdl::FinishPendingLoads);
    }
    for (MdlHandle h : handles) report(h);
    for (size_t i = 0; i < handles.size(); i += 2) vcall<void>(t.mdl, mdl::FlushHandle, handles[i], static_cast<int>(g64dc::kFlushVCollide));
    for (MdlHandle h : handles) vcall<void*>(t.mdl, mdl::GetVCollide, h);
    for (MdlHandle h : handles) report(h);
    vcall<void>(t.mdl, mdl::FlushAll, static_cast<int>(g64dc::kFlushAll));
    for (MdlHandle h : handles) report(h);
    for (MdlHandle h : handles) vcall<int>(t.mdl, mdl::Release, h);
    shutDown(t);
}

}   // namespace scene
}   // namespace dctest
