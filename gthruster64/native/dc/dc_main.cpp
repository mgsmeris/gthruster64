// The binary face of our datacache.dll: CreateInterface, the `cvar` data export, and the three interface objects
// with their stock slot counts (VDataCache003 15, MDLCache004 46, VStudioDataCache005 7).
//
// Phase 1 implements the IAppSystem slots of each object (Connect, Disconnect, QueryInterface, Init, Shutdown)
// with the stock contract (docs/gmod-datacache.md 1.3, 2.1, 4). Every other slot reports once and returns 0
// (null, false, no-op); the data path arrives in phases 2 and 3. The DLL exports no G64TestedBuilds, so the
// redirect loader refuses to load it in the game.
//
// Objects: the stock DLL serves VStudioDataCache005 as the MDLCache object plus 16 with thunks that adjust
// `this`. We serve three separate objects instead; nothing outside the DLL can tell, because every caller
// holds the interface pointer it was given and never converts between them.
#include "gmod/imdlcache_gmod.h"
#include "../fs/report.h"

#include <atomic>
#include <cstring>
#include <utility>

// The stock DLL exports the engine's ICvar pointer (docs 1.4). Connect writes it; other modules read it.
extern "C" __declspec(dllexport) void* cvar;

namespace g64dc {
namespace {

using CreateInterfaceFn = void* (*)(const char* name, int* returnCode);

constexpr int kInitOk = 1;           // InitReturnVal_t::INIT_OK
constexpr int kInterfaceOk = 0;      // IFACE_OK
constexpr int kInterfaceFailed = 1;  // IFACE_FAILED

// The interfaces connected from the host's factory. Stock connects a long tier list (docs 4); these are the
// ones its code calls, and the first four are the ones whose absence makes Connect fail.
struct HostInterfaces {
    void* cvar = nullptr;
    void* fileSystem = nullptr;
    void* materialSystem = nullptr;
    void* hardwareConfig = nullptr;
    void* queuedLoader = nullptr;
    void* studioRender = nullptr;
    void* physicsCollision = nullptr;

    bool complete() const { return hardwareConfig && physicsCollision && studioRender && materialSystem; }
};

HostInterfaces g_host;

void* g_mdlCacheObject;
void* g_studioDataCacheObject;
void* g_dataCacheObject;

enum class Face { DataCache, MdlCache, StudioDataCache };

const char* slotName(Face face, int slot) {
    switch (face) {
    case Face::DataCache: return dataCacheSlotName(slot);
    case Face::MdlCache: return mdlSlotName(slot);
    case Face::StudioDataCache: return studioSlotName(slot);
    }
    return "?";
}

const char* faceName(Face face) {
    switch (face) {
    case Face::DataCache: return kDataCacheName;
    case Face::MdlCache: return kMdlCacheName;
    case Face::StudioDataCache: return kStudioDataCacheName;
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------
// Slots that are not implemented yet: report the slot once, return zero.

constexpr int kMaxSlots = kMdlCacheSlotCount;
std::atomic<bool> g_reported[3][kMaxSlots];

template <Face F, int Slot>
int64_t unimplementedSlot() {
    if (!g_reported[static_cast<int>(F)][Slot].exchange(true))
        g64fs::report("datacache: slot %d (%s) of %s is not implemented in this build\n", Slot, slotName(F, Slot), faceName(F));
    return 0;
}

template <Face F, int... Slots>
void fillUnimplemented(void** vtable, std::integer_sequence<int, Slots...>) {
    ((vtable[Slots] = reinterpret_cast<void*>(&unimplementedSlot<F, Slots>)), ...);
}

// ---------------------------------------------------------------------------------------------
// IAppSystem

void* queryInterface(const char* name) {
    if (!name) return nullptr;
    if (!std::strcmp(name, kMdlCacheName)) return g_mdlCacheObject;
    if (!std::strcmp(name, kStudioDataCacheName)) return g_studioDataCacheObject;
    if (!std::strcmp(name, kDataCacheName)) return g_dataCacheObject;
    return nullptr;
}

void* ask(CreateInterfaceFn factory, const char* name) { return factory(name, nullptr); }

bool connect(void*, CreateInterfaceFn factory) {
    if (!factory) return false;
    g_host.cvar = ask(factory, "VEngineCvar004");
    ::cvar = g_host.cvar;
    g_host.fileSystem = ask(factory, "VFileSystem022");
    g_host.materialSystem = ask(factory, "VMaterialSystem080");
    g_host.hardwareConfig = ask(factory, "MaterialSystemHardwareConfig012");
    g_host.queuedLoader = ask(factory, "QueuedLoaderVersion004");
    g_host.studioRender = ask(factory, "VStudioRender025");
    g_host.physicsCollision = ask(factory, "VPhysicsCollision007");
    return g_host.complete();
}

void disconnect(void*) { g_host = HostInterfaces(); }
void* queryInterfaceSlot(void*, const char* name) { return queryInterface(name); }
int init(void*) { return kInitOk; }
void shutdown(void*) {}

// ---------------------------------------------------------------------------------------------
// The vtables

void* g_dataCacheVtable[kDataCacheSlotCount];
void* g_mdlCacheVtable[kMdlCacheSlotCount];
void* g_studioDataCacheVtable[kStudioDataCacheSlotCount];

struct InterfaceObject {
    void** vtable;
};

InterfaceObject g_dataCache = {g_dataCacheVtable};
InterfaceObject g_mdlCache = {g_mdlCacheVtable};
InterfaceObject g_studioDataCache = {g_studioDataCacheVtable};

void setAppSystemSlots(void** vtable) {
    vtable[appsystem::Connect] = reinterpret_cast<void*>(&connect);
    vtable[appsystem::Disconnect] = reinterpret_cast<void*>(&disconnect);
    vtable[appsystem::QueryInterface] = reinterpret_cast<void*>(&queryInterfaceSlot);
    vtable[appsystem::Init] = reinterpret_cast<void*>(&init);
    vtable[appsystem::Shutdown] = reinterpret_cast<void*>(&shutdown);
}

// The vtables are filled by a static initialiser: a DLL needs them before anyone calls CreateInterface.
struct VtableBuilder {
    VtableBuilder() {
        fillUnimplemented<Face::DataCache>(g_dataCacheVtable, std::make_integer_sequence<int, kDataCacheSlotCount>());
        fillUnimplemented<Face::MdlCache>(g_mdlCacheVtable, std::make_integer_sequence<int, kMdlCacheSlotCount>());
        fillUnimplemented<Face::StudioDataCache>(g_studioDataCacheVtable,
                                                 std::make_integer_sequence<int, kStudioDataCacheSlotCount>());
        setAppSystemSlots(g_dataCacheVtable);
        setAppSystemSlots(g_mdlCacheVtable);
        setAppSystemSlots(g_studioDataCacheVtable);
        g_dataCacheObject = &g_dataCache;
        g_mdlCacheObject = &g_mdlCache;
        g_studioDataCacheObject = &g_studioDataCache;
    }
} g_vtableBuilder;

}   // namespace
}   // namespace g64dc

extern "C" {

void* cvar = nullptr;

__declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    void* object = g64dc::queryInterface(name);
    if (returnCode) *returnCode = object ? g64dc::kInterfaceOk : g64dc::kInterfaceFailed;
    return object;
}

}   // extern "C"
