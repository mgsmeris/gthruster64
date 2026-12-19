// The binary face of our datacache.dll: CreateInterface, the `cvar` data export, and the three interface objects
// with their stock slot counts (VDataCache003 15, MDLCache004 46, VStudioDataCache005 7).
//
// Objects: the stock DLL serves VStudioDataCache005 as the MDLCache object plus 16 with thunks that adjust
// `this`. We serve three separate objects instead; nothing outside the DLL can tell, because every caller holds
// the interface pointer it was given and never converts between them (docs/datacache-rewrite.md 9). Every slot
// forwards to the one MdlCache or DataCache of the process.
//
// G64TestedBuilds (tested_builds.h) lets the redirect loader serve it in the game when mod_datacache is on.
#include "data_cache.h"
#include "mdl_cache.h"
#include "ext_interface.h"
#include "../tested_builds.h"

#include <cstring>

// The stock DLL exports the engine's ICvar pointer (docs 1.4). Connect writes it; other modules read it.
extern "C" __declspec(dllexport) void* cvar;

namespace g64dc {
namespace {

constexpr int kInitOk = 1;           // InitReturnVal_t::INIT_OK
constexpr int kInterfaceOk = 0;      // IFACE_OK
constexpr int kInterfaceFailed = 1;  // IFACE_FAILED

struct InterfaceObject {
    void** vtable;
};

void* g_dataCacheVtable[kDataCacheSlotCount];
void* g_mdlCacheVtable[kMdlCacheSlotCount];
void* g_studioDataCacheVtable[kStudioDataCacheSlotCount];

InterfaceObject g_dataCacheObject = {g_dataCacheVtable};
InterfaceObject g_mdlCacheObject = {g_mdlCacheVtable};
InterfaceObject g_studioDataCacheObject = {g_studioDataCacheVtable};

// Turns a member function into a vtable entry: the interface object is ignored, the process-wide cache is used.
template <auto Method, class Owner>
struct Slot;
template <class Owner, class R, class... A, R (Owner::*Method)(A...)>
struct Slot<Method, Owner> {
    static R call(void*, A... args) { return (instance().*Method)(args...); }
    static Owner& instance();
};
template <class Owner, class R, class... A, R (Owner::*Method)(A...)>
Owner& Slot<Method, Owner>::instance() {
    if constexpr (std::is_same_v<Owner, MdlCache>) return modelCache();
    else return dataCache();
}

template <auto Method>
void* mdlSlot() { return reinterpret_cast<void*>(&Slot<Method, MdlCache>::call); }
template <auto Method>
void* dataSlot() { return reinterpret_cast<void*>(&Slot<Method, DataCache>::call); }

// ---------------------------------------------------------------------------------------------
// IAppSystem. The three objects are connected and initialised one after the other; the process-wide cache
// connects on the first Connect and disconnects on the last Disconnect.

int g_connected;

// The MDL and studio objects answer for the two cache interfaces; only the data cache object also serves itself.
void* queryInterface(const char* name, bool dataCacheObject) {
    if (!name) return nullptr;
    if (!std::strcmp(name, kMdlCacheName)) return &g_mdlCacheObject;
    if (!std::strcmp(name, kStudioDataCacheName)) return &g_studioDataCacheObject;
    if (dataCacheObject && !std::strcmp(name, kDataCacheName)) return &g_dataCacheObject;
    if (!std::strcmp(name, ext::kDataCacheName)) return dataCacheExtension();
    return nullptr;
}

bool connect(void*, void* factory) {
    if (!factory) return false;
    if (g_connected == 0) {
        ::cvar = reinterpret_cast<MdlCache::FactoryFn>(factory)("VEngineCvar004", nullptr);
        if (!modelCache().connect(reinterpret_cast<MdlCache::FactoryFn>(factory))) return false;
    }
    ++g_connected;
    return true;
}

void disconnect(void*) {
    if (g_connected > 0 && --g_connected == 0) modelCache().disconnect();
}

void* queryInterfaceSlot(void* self, const char* name) { return queryInterface(name, self == &g_dataCacheObject); }

int initDataCache(void*) {
    dataCache().init();
    return kInitOk;
}
int initMdlCache(void*) { return modelCache().init(); }
int initStudioDataCache(void*) { return kInitOk; }

void shutdownDataCache(void*) { dataCache().shutdown(); }
void shutdownMdlCache(void*) { modelCache().shutdown(); }
void shutdownStudioDataCache(void*) {}

void setAppSystemSlots(void** vtable, int (*init)(void*), void (*shutdown)(void*)) {
    vtable[appsystem::Connect] = reinterpret_cast<void*>(&connect);
    vtable[appsystem::Disconnect] = reinterpret_cast<void*>(&disconnect);
    vtable[appsystem::QueryInterface] = reinterpret_cast<void*>(&queryInterfaceSlot);
    vtable[appsystem::Init] = reinterpret_cast<void*>(init);
    vtable[appsystem::Shutdown] = reinterpret_cast<void*>(shutdown);
}

// The vtables are filled by a static initialiser: a DLL needs them before anyone calls CreateInterface.
struct VtableBuilder {
    VtableBuilder() {
        setAppSystemSlots(g_dataCacheVtable, &initDataCache, &shutdownDataCache);
        setAppSystemSlots(g_mdlCacheVtable, &initMdlCache, &shutdownMdlCache);
        setAppSystemSlots(g_studioDataCacheVtable, &initStudioDataCache, &shutdownStudioDataCache);

        void** m = g_mdlCacheVtable;
        m[mdl::SetCacheNotify] = mdlSlot<&MdlCache::setCacheNotify>();
        m[mdl::FindMDL] = mdlSlot<&MdlCache::findMdl>();
        m[mdl::AddRef] = mdlSlot<&MdlCache::addRef>();
        m[mdl::Release] = mdlSlot<&MdlCache::release>();
        m[mdl::GetRef] = mdlSlot<&MdlCache::getRef>();
        m[mdl::GetStudioHdr] = mdlSlot<&MdlCache::getStudioHdr>();
        m[mdl::GetHardwareData] = mdlSlot<&MdlCache::getHardwareData>();
        m[mdl::GetVCollideScaled] = mdlSlot<&MdlCache::getVCollideScaled>();
        m[mdl::GetVCollide] = mdlSlot<&MdlCache::getVCollide>();
        m[mdl::GetAnimBlock] = mdlSlot<&MdlCache::getAnimBlock>();
        m[mdl::GetVirtualModel] = mdlSlot<&MdlCache::getVirtualModel>();
        m[mdl::GetAutoplayList] = mdlSlot<&MdlCache::getAutoplayList>();
        m[mdl::GetVertexData] = mdlSlot<&MdlCache::getVertexData>();
        m[mdl::TouchAllData] = mdlSlot<&MdlCache::touchAllData>();
        m[mdl::SetUserData] = mdlSlot<&MdlCache::setUserData>();
        m[mdl::GetUserData] = mdlSlot<&MdlCache::getUserData>();
        m[mdl::IsErrorModel] = mdlSlot<&MdlCache::isErrorModel>();
        m[mdl::FlushHandle] = mdlSlot<&MdlCache::flushHandle>();
        m[mdl::FlushAll] = mdlSlot<&MdlCache::flushAll>();
        m[mdl::GetModelName] = mdlSlot<&MdlCache::getModelName>();
        m[mdl::GetVirtualModelFast] = mdlSlot<&MdlCache::getVirtualModelFast>();
        m[mdl::BeginLock] = mdlSlot<&MdlCache::beginLock>();
        m[mdl::EndLock] = mdlSlot<&MdlCache::endLock>();
        m[mdl::GetFrameUnlockCounterPtrOld] = mdlSlot<&MdlCache::getFrameUnlockCounterPtrOld>();
        m[mdl::FinishPendingLoads] = mdlSlot<&MdlCache::finishPendingLoads>();
        m[mdl::GetVCollideEx] = mdlSlot<&MdlCache::getVCollideEx>();
        m[mdl::GetVCollideSize] = mdlSlot<&MdlCache::getVCollideSize>();
        m[mdl::GetAsyncLoad] = mdlSlot<&MdlCache::getAsyncLoad>();
        m[mdl::SetAsyncLoad] = mdlSlot<&MdlCache::setAsyncLoad>();
        m[mdl::BeginMapLoad] = mdlSlot<&MdlCache::beginMapLoad>();
        m[mdl::EndMapLoad] = mdlSlot<&MdlCache::endMapLoad>();
        m[mdl::MarkAsLoaded] = mdlSlot<&MdlCache::markAsLoaded>();
        m[mdl::InitPreloadData] = mdlSlot<&MdlCache::initPreloadData>();
        m[mdl::ShutdownPreloadData] = mdlSlot<&MdlCache::shutdownPreloadData>();
        m[mdl::IsDataLoaded] = mdlSlot<&MdlCache::isDataLoaded>();
        m[mdl::GetFrameUnlockCounterPtr] = mdlSlot<&MdlCache::getFrameUnlockCounterPtr>();
        m[mdl::LockStudioHdr] = mdlSlot<&MdlCache::lockStudioHdr>();
        m[mdl::UnlockStudioHdr] = mdlSlot<&MdlCache::unlockStudioHdr>();
        m[mdl::PreloadModel] = mdlSlot<&MdlCache::preloadModel>();
        m[mdl::ResetErrorModelStatus] = mdlSlot<&MdlCache::resetErrorModelStatus>();
        m[mdl::MarkFrame] = mdlSlot<&MdlCache::markFrame>();

        g_studioDataCacheVtable[studio::VerifyHeaders] = mdlSlot<&MdlCache::verifyHeaders>();
        g_studioDataCacheVtable[studio::CacheVertexData] = mdlSlot<&MdlCache::cacheVertexData>();

        void** d = g_dataCacheVtable;
        d[datacache::SetSize] = dataSlot<&DataCache::setSize>();
        d[datacache::SetOptions] = dataSlot<&DataCache::setOptions>();
        d[datacache::SetSectionLimits] = dataSlot<&DataCache::setSectionLimits>();
        d[datacache::GetStatus] = dataSlot<&DataCache::getStatus>();
        d[datacache::AddSection] = dataSlot<&DataCache::addSection>();
        d[datacache::RemoveSection] = dataSlot<&DataCache::removeSection>();
        d[datacache::FindSection] = dataSlot<&DataCache::findSection>();
        d[datacache::Purge] = dataSlot<&DataCache::purge>();
        d[datacache::Flush] = dataSlot<&DataCache::flush>();
        d[datacache::OutputReport] = dataSlot<&DataCache::outputReport>();
    }
} g_vtableBuilder;

}   // namespace

void* dataCacheInterface() { return &g_dataCacheObject; }

}   // namespace g64dc

extern "C" {

void* cvar = nullptr;

__declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    void* object = g64dc::queryInterface(name, true);
    if (returnCode) *returnCode = object ? g64dc::kInterfaceOk : g64dc::kInterfaceFailed;
    return object;
}

}   // extern "C"
