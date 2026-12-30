// Test host for datacache.dll: loads a datacache DLL (the game's or ours) next to fakes of everything it
// connects to, the way the launcher would, but without the game. The fakes stand in for the material system,
// its hardware config, the collision system, the studio renderer and the queued loader; the file system is a
// real filesystem_stdio.dll (the game's, or ours) with the game's search paths. Nothing here launches the game
// and no game file is written.
#pragma once
#include "deep.h"
#include "gmod/g64_ext.h"
#include "gmod/imdlcache_gmod.h"
#include "gmod/studio_gmod.h"
#include "../conform/fsslots.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace dctest {

using namespace g64dc;

constexpr const char* kGameDir = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";

// ---------------------------------------------------------------------------------------------
// Fakes: an interface object whose slots are typed functions where the test needs them and traps elsewhere.

inline int g_trapCalls = 0;   // slots a datacache called that the fake does not provide

template <class Tag, int Slot>
int64_t trapSlot() {
    ++g_trapCalls;
    std::fprintf(stderr, "fake %s: unexpected call of slot %d\n", Tag::kName, Slot);
    return 0;
}

template <class Tag, int... Slots>
void fillTraps(void** table, std::integer_sequence<int, Slots...>) {
    ((table[Slots] = reinterpret_cast<void*>(&trapSlot<Tag, Slots>)), ...);
}

constexpr int kFakeSlots = 160;

template <class Tag>
class FakeInterface {
public:
    FakeInterface() {
        fillTraps<Tag>(table_, std::make_integer_sequence<int, kFakeSlots>());
        vptr_ = table_;
    }
    void set(int slot, void* function) { table_[slot] = function; }
    void* object() { return this; }

private:
    void** vptr_;
    void* table_[kFakeSlots];
};

// What the fake collision system makes of a .phy: one record per solid, so a replay can compare solids.
struct FakeSolid {
    uint32_t size;
    uint64_t hash;
};

inline uint64_t hashFakeSolid(const void* solid) {
    const FakeSolid* s = static_cast<const FakeSolid*>(solid);
    return s->hash ^ (static_cast<uint64_t>(s->size) << 32);
}

struct HwConfigTag { static constexpr const char* kName = "MaterialSystemHardwareConfig012"; };
struct PhysicsTag { static constexpr const char* kName = "VPhysicsCollision007"; };
struct StudioRenderTag { static constexpr const char* kName = "VStudioRender025"; };
struct MaterialSystemTag { static constexpr const char* kName = "VMaterialSystem080"; };
struct QueuedLoaderTag { static constexpr const char* kName = "QueuedLoaderVersion004"; };

inline int g_dxSupportLevel = 90;
inline int g_materialCallbacks = 0;
inline int g_loadModelCalls = 0;
inline int g_unloadModelCalls = 0;
inline int g_vcollideLoads = 0;
inline int g_vcollideUnloads = 0;

// IMaterialSystemHardwareConfig slot 32: GetDXSupportLevel (docs/gmod-datacache.md 3.4).
inline int fakeDxSupportLevel(void*) { return g_dxSupportLevel; }

// IPhysicsCollision slot 17: CollideSize of a solid.
inline int fakeCollideSize(void*, const void* solid) { return solid ? static_cast<int>(static_cast<const FakeSolid*>(solid)->size) : 0; }

// IPhysicsCollision slot 36: VCollideLoad(vcollide_t*, solidCount, buffer, size, swap). The buffer is the .phy
// without its header: solidCount blocks of (int size, bytes), then the key values text.
inline void fakeVCollideLoad(void*, VCollideImage* out, int solidCount, const char* buffer, int size, bool) {
    ++g_vcollideLoads;
    std::memset(out, 0, sizeof *out);
    FakeSolid** solids = static_cast<FakeSolid**>(std::malloc(sizeof(FakeSolid*) * static_cast<size_t>(solidCount > 0 ? solidCount : 1)));
    int offset = 0;
    int made = 0;
    for (; made < solidCount && offset + 4 <= size; ++made) {
        int length = 0;
        std::memcpy(&length, buffer + offset, 4);
        offset += 4;
        if (length < 0 || length > size - offset) break;
        Fnv h;
        h.bytes(buffer + offset, static_cast<size_t>(length));
        solids[made] = new FakeSolid{static_cast<uint32_t>(length), h.result()};
        offset += length;
    }
    const int rest = size - offset;
    char* keyValues = static_cast<char*>(std::malloc(static_cast<size_t>(rest > 0 ? rest : 0) + 1));
    if (rest > 0) std::memcpy(keyValues, buffer + offset, static_cast<size_t>(rest));
    keyValues[rest > 0 ? rest : 0] = 0;
    out->solidCountAndPacked = static_cast<uint16_t>(made & 0x7FFF);
    out->descSize = static_cast<uint16_t>(rest > 0 ? rest : 0);
    out->solids = reinterpret_cast<void**>(solids);
    out->keyValues = keyValues;
}

inline void fakeVCollideUnload(void*, VCollideImage*) { ++g_vcollideUnloads; }

// The collision system's scaling calls (CPhysCollide to query model to convexes to a new CPhysCollide), as the stock
// datacache.dll makes them for a scaled collision set. A solid has a query model whose shape is derived from its hash.
struct QueryModelTag { static constexpr const char* kName = "ICollisionQuery"; };

struct FakeConvex {
    uint64_t hash;
};

struct FakeQueryModel {
    FakeInterface<QueryModelTag> face;   // first member: the object pointer is the vtable pointer
    const FakeSolid* solid;
};

inline int fakeQueryConvexCount(void* self) { return 1 + static_cast<int>(static_cast<FakeQueryModel*>(self)->solid->hash % 3); }
inline int fakeQueryTriangleCount(void* self, int convex) {
    return 1 + static_cast<int>(((static_cast<FakeQueryModel*>(self)->solid->hash >> 8) + static_cast<uint64_t>(convex)) % 4);
}
inline void fakeQueryTriangleVerts(void* self, int convex, int triangle, float* nineFloats) {
    const uint64_t hash = static_cast<FakeQueryModel*>(self)->solid->hash;
    for (int k = 0; k < 9; ++k)
        nineFloats[k] = static_cast<float>((hash >> (k * 3) & 0xFF) + static_cast<uint64_t>(convex * 7 + triangle * 13 + k)) * 0.37f - 11.0f;
}

inline int g_scaleQueries = 0;
inline void* fakeCreateQueryModel(void*, const void* solid) {
    ++g_scaleQueries;
    auto* query = new FakeQueryModel;
    query->face.set(1, reinterpret_cast<void*>(&fakeQueryConvexCount));
    query->face.set(2, reinterpret_cast<void*>(&fakeQueryTriangleCount));
    query->face.set(4, reinterpret_cast<void*>(&fakeQueryTriangleVerts));
    query->solid = static_cast<const FakeSolid*>(solid);
    return query;
}
inline void fakeDestroyQueryModel(void*, void* query) { delete static_cast<FakeQueryModel*>(query); }

// ConvexFromVerts(Vector** vertices, int count): the hash covers the vertices' bit patterns in order.
inline void* fakeConvexFromVerts(void*, float** vertices, int count) {
    Fnv h;
    for (int i = 0; i < count; ++i) h.bytes(vertices[i], 3 * sizeof(float));
    return new FakeConvex{h.result()};
}

// ConvertConvexToCollide(CPhysConvex** convexes, int count): the new solid is derived from the convexes in order.
inline void* fakeConvertConvexToCollide(void*, FakeConvex** convexes, int count) {
    Fnv h;
    for (int i = 0; i < count; ++i) h.bytes(&convexes[i]->hash, sizeof(uint64_t));
    return new FakeSolid{static_cast<uint32_t>(16 * count), h.result()};
}


// IStudioRender slot 10: LoadModel(studiohdr, vtxData, studiohwdata_t*). Fills what deep::hardwareData reads.
inline bool (*g_loadModelRefuses)(const void* studioHdr, const void* vtx) = nullptr;   // a test's rule for refusing a model

inline bool fakeLoadModel(void*, const void* studioHdr, const void* vtx, StudioHwDataImage* out) {
    ++g_loadModelCalls;
    if (g_loadModelRefuses && g_loadModelRefuses(studioHdr, vtx)) return false;
    const ByteView header(studioHdr, hdr::Size);
    const ByteView vtxHeader(vtx, vtx::VerifySize);
    const int lods = vtxHeader.i32(vtx::NumLods);
    out->rootLod = header.u8(hdr::RootLod);
    out->numLods = lods;
    out->numStudioMeshes = header.i32(hdr::NumBodyParts);
    deep::LodImage* images = static_cast<deep::LodImage*>(std::calloc(static_cast<size_t>(lods > 0 ? lods : 1), sizeof(deep::LodImage)));
    for (int i = 0; i < lods; ++i) {
        images[i].switchPoint = static_cast<float>(i) * 100.0f;
        images[i].numMaterials = header.i32(hdr::NumTextures);
    }
    out->lods = images;
    return true;
}

inline void fakeUnloadModel(void*, StudioHwDataImage* hw) {
    ++g_unloadModelCalls;
    std::free(hw->lods);
    hw->lods = nullptr;
}

// G64StudioRender001 as a studio renderer of ours would serve it: a build finishes after `pendingFinishes` calls of
// FinishModel, or never when `neverFinish` is set; `failAll` makes every build fail, `refuseAll` leaves every model to LoadModel. Each call
// of FinishModel takes `stepMilliseconds` of the caller's time.
struct FakeStudioExt final : g64dc::ext::IG64StudioRender {
    struct Build {
        const void* studioHdr;
        const void* vtx;
        int calls = 0;
    };
    int pendingFinishes = 2;
    int stepMilliseconds = 0;
    bool neverFinish = false;
    bool failAll = false;
    bool refuseAll = false;
    int prepared = 0, finished = 0, failed = 0, cancelled = 0, refused = 0;
    int finishCalls = 0;
    std::map<const void*, int> finishCallsOf;   // by studiohdr

    g64dc::ext::ModelBuild* PrepareModel(const g64dc::ext::PrepareDesc& desc, G64Counter*) override {
        if (refuseAll) {
            ++refused;
            return nullptr;
        }
        ++prepared;
        return reinterpret_cast<g64dc::ext::ModelBuild*>(new Build{desc.studioHdr, desc.vtxData});
    }
    g64dc::ext::FinishResult FinishModel(g64dc::ext::ModelBuild* handle, StudioHwDataImage* out, uint64_t) override {
        Build* build = reinterpret_cast<Build*>(handle);
        ++finishCalls;
        ++finishCallsOf[build->studioHdr];
        if (stepMilliseconds) Sleep(static_cast<DWORD>(stepMilliseconds));
        if (neverFinish || ++build->calls <= pendingFinishes) return g64dc::ext::FinishResult::Pending;
        const bool ok = !failAll && fakeLoadModel(nullptr, build->studioHdr, build->vtx, out);
        ++(ok ? finished : failed);
        delete build;
        return ok ? g64dc::ext::FinishResult::Ready : g64dc::ext::FinishResult::Failed;
    }
    void CancelModel(g64dc::ext::ModelBuild* handle) override {
        ++cancelled;
        delete reinterpret_cast<Build*>(handle);
    }
};

// G64MaterialSystem001: the names the datacache asked to have warmed, from whichever thread.
class FakeMaterialExt final : public g64dc::ext::IG64MaterialSystem {
public:
    unsigned holdFor = 0;   // milliseconds the first call takes

    void PrefetchMaterial(const char* name, G64Priority) override {
        const int inside = ++inside_;
        bool first;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            first = names_.empty();
            names_.push_back(name);
            threads_.push_back(GetCurrentThreadId());
            mostAtOnce_ = (std::max)(mostAtOnce_, inside);
        }
        if (first && holdFor) Sleep(holdFor);
        --inside_;
    }
    std::vector<std::string> asked() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return names_;
    }
    // Returns when `count` names were asked for, or after ten seconds.
    void waitFor(size_t count) const {
        for (int i = 0; i < 2000 && asked().size() < count; ++i) Sleep(5);
    }
    int mostAtOnce() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return mostAtOnce_;
    }
    size_t onOtherThreads(DWORD thread) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<size_t>(std::count_if(threads_.begin(), threads_.end(), [thread](DWORD id) { return id != thread; }));
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> names_;
    std::vector<DWORD> threads_;
    std::atomic<int> inside_{0};
    int mostAtOnce_ = 0;
};

// IMaterialSystem slots 44-47: Add/RemoveReleaseFunc, Add/RemoveRestoreFunc.
inline void fakeMaterialCallback(void*, void*) { ++g_materialCallbacks; }

// IQueuedLoader slots 19 and 20: IsBatching, IsDynamic. Outside a map load neither is true.
inline bool fakeQueuedLoaderFalse(void*) { return false; }

// ICvar (VEngineCvar004) for the census: slot 5 is AllocateDLLIdentifier, slot 6 RegisterConCommand. The
// registered objects are kept; ConCommandBase's x64 layout is vptr 0, next 8, registered 16, name 24, help 32, flags 40.
struct CvarTag { static constexpr const char* kName = "VEngineCvar004"; };

struct RegisteredCommand {
    std::string name;
    std::string help;
    uint32_t flags;
    std::string defaultValue;   // a ConVar's default string; empty for a command
    void* object = nullptr;     // the registered object, for tests that read its memory
};

inline std::vector<RegisteredCommand>& registeredCommands() {
    static std::vector<RegisteredCommand> commands;
    return commands;
}

inline int fakeAllocateDllIdentifier(void*) { return 1; }
inline void fakeUnregisterConCommands(void*, int) {}

// Slot 33 is ProcessQueuedMaterialThreadConVarSets: the stock DLL's ConVar_Register (1C790) calls it last
// (call [rax+0x108] at 1C833); nothing is queued here.
inline void fakeProcessQueuedConVarSets(void*) {}

// Slot 20 CallGlobalChangeCallbacks and slot 28 IsMaterialThreadSetAllowed: what a ConVar calls when the console changes it.
inline void fakeCallGlobalChangeCallbacks(void*, void*, const char*, float) {}
inline bool fakeIsMaterialThreadSetAllowed(void*) { return true; }

inline void fakeRegisterConCommand(void*, void* command) {
    const uint8_t* bytes = static_cast<const uint8_t*>(command);
    const auto text = [&](size_t offset) {
        const char* p = nullptr;
        std::memcpy(&p, bytes + offset, sizeof p);
        return p ? std::string(p) : std::string();
    };
    RegisteredCommand c;
    c.object = command;
    c.name = text(24);
    c.help = text(32);
    std::memcpy(&c.flags, bytes + 40, sizeof c.flags);
    registeredCommands().push_back(std::move(c));
}

class FakeCvar {
public:
    FakeCvar() {
        cvar_.set(5, reinterpret_cast<void*>(&fakeAllocateDllIdentifier));
        cvar_.set(6, reinterpret_cast<void*>(&fakeRegisterConCommand));
        cvar_.set(8, reinterpret_cast<void*>(&fakeUnregisterConCommands));
        cvar_.set(20, reinterpret_cast<void*>(&fakeCallGlobalChangeCallbacks));
        cvar_.set(28, reinterpret_cast<void*>(&fakeIsMaterialThreadSetAllowed));
        cvar_.set(33, reinterpret_cast<void*>(&fakeProcessQueuedConVarSets));
    }
    void* object() { return cvar_.object(); }

private:
    FakeInterface<CvarTag> cvar_;
};

// The set of fakes a datacache connects to. One world serves any number of cache instances.
class FakeWorld {
public:
    FakeWorld() {
        hardwareConfig_.set(32, reinterpret_cast<void*>(&fakeDxSupportLevel));
        physics_.set(1, reinterpret_cast<void*>(&fakeConvexFromVerts));
        physics_.set(14, reinterpret_cast<void*>(&fakeConvertConvexToCollide));
        physics_.set(17, reinterpret_cast<void*>(&fakeCollideSize));
        physics_.set(42, reinterpret_cast<void*>(&fakeCreateQueryModel));
        physics_.set(43, reinterpret_cast<void*>(&fakeDestroyQueryModel));
        physics_.set(36, reinterpret_cast<void*>(&fakeVCollideLoad));
        physics_.set(37, reinterpret_cast<void*>(&fakeVCollideUnload));
        studioRender_.set(10, reinterpret_cast<void*>(&fakeLoadModel));
        studioRender_.set(11, reinterpret_cast<void*>(&fakeUnloadModel));
        for (int slot : {44, 45, 46, 47}) materialSystem_.set(slot, reinterpret_cast<void*>(&fakeMaterialCallback));
        queuedLoader_.set(19, reinterpret_cast<void*>(&fakeQueuedLoaderFalse));
        queuedLoader_.set(20, reinterpret_cast<void*>(&fakeQueuedLoaderFalse));
    }

    void setFileSystem(void* fileSystem) { fileSystem_ = fileSystem; }
    void setCvar(void* cvar) { cvar_ = cvar; }
    void setWithoutStudioRender(bool without) { withoutStudioRender_ = without; }
    void setExtensions(g64dc::ext::IG64StudioRender* studio, g64dc::ext::IG64MaterialSystem* material) {
        studioExt_ = studio;
        materialExt_ = material;
    }

    void* find(const char* name) {
        if (!std::strcmp(name, "VEngineCvar004")) return cvar_;
        if (!std::strcmp(name, "VFileSystem022")) return fileSystem_;
        if (!std::strcmp(name, "MaterialSystemHardwareConfig012")) return hardwareConfig_.object();
        if (!std::strcmp(name, "VPhysicsCollision007")) return physics_.object();
        if (!std::strcmp(name, "VStudioRender025")) return withoutStudioRender_ ? nullptr : studioRender_.object();
        if (!std::strcmp(name, "VMaterialSystem080")) return materialSystem_.object();
        if (!std::strcmp(name, "QueuedLoaderVersion004")) return queuedLoader_.object();
        if (!std::strcmp(name, g64dc::ext::kStudioRenderName)) return studioExt_;
        if (!std::strcmp(name, g64dc::ext::kMaterialSystemName)) return materialExt_;
        return nullptr;
    }

private:
    FakeInterface<HwConfigTag> hardwareConfig_;
    FakeInterface<PhysicsTag> physics_;
    FakeInterface<StudioRenderTag> studioRender_;
    FakeInterface<MaterialSystemTag> materialSystem_;
    FakeInterface<QueuedLoaderTag> queuedLoader_;
    void* fileSystem_ = nullptr;
    void* cvar_ = nullptr;
    bool withoutStudioRender_ = false;
    g64dc::ext::IG64StudioRender* studioExt_ = nullptr;
    g64dc::ext::IG64MaterialSystem* materialExt_ = nullptr;
};

inline FakeWorld*& activeWorld() {
    static FakeWorld* world = nullptr;
    return world;
}

// The factory handed to Connect. A plain function, as the engine's is: it reads the active world.
inline void* factoryFunction(const char* name, int* returnCode) {
    void* found = activeWorld() ? activeWorld()->find(name) : nullptr;
    if (returnCode) *returnCode = found ? 0 : 1;
    return found;
}

// ---------------------------------------------------------------------------------------------
// Loading DLLs.

using CreateInterfaceFn = void* (*)(const char*, int*);

class Module {
public:
    bool load(const std::string& path, const std::string& dependencyDir) {
        if (!dependencyDir.empty()) SetDllDirectoryA(dependencyDir.c_str());
        handle_ = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!handle_) {
            error_ = "LoadLibrary failed, error " + std::to_string(GetLastError());
            return false;
        }
        create_ = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(handle_, "CreateInterface"));
        if (!create_) error_ = "no CreateInterface export";
        return create_ != nullptr;
    }
    void* interfaceNamed(const char* name) const { return create_ ? create_(name, nullptr) : nullptr; }
    void* symbol(const char* name) const { return handle_ ? reinterpret_cast<void*>(GetProcAddress(handle_, name)) : nullptr; }
    const std::string& error() const { return error_; }
    HMODULE handle() const { return handle_; }

private:
    HMODULE handle_ = nullptr;
    CreateInterfaceFn create_ = nullptr;
    std::string error_;
};

// A file system module with the game's content mounted as GAME, GMod's own as MOD too, through the main interface of VFileSystem022.
class FileSystemHost {
public:
    bool load(const std::string& dllPath) {
        if (!module_.load(dllPath, std::string(kGameDir) + "\\bin\\win64")) return false;
        main_ = module_.interfaceNamed("VFileSystem022");
        if (!main_) return false;
        conform::vcall<bool>(main_, conform::M_Connect, reinterpret_cast<void*>(&factoryFunction));
        conform::vcall<int>(main_, conform::M_Init);
        return true;
    }

    // The content the corpus models come from: the GMod folder and the Source engine VPKs. GMod's own pack and folder are MOD as
    // well, each before its GAME entry and the pack first, as the game mounts them: the shader files are read under that ID.
    void mountGameContent() {
        const std::string root = kGameDir;
        const auto mount = [&](const char* path, const char* pathId) {
            conform::vcall<void>(main_, conform::M_AddSearchPath, (root + "\\" + path).c_str(), pathId, 1);
        };
        mount("garrysmod\\garrysmod_dir.vpk", "MOD");
        for (const char* vpk : {"garrysmod\\garrysmod_dir.vpk", "sourceengine\\content_hl2_dir.vpk", "sourceengine\\hl2_misc_dir.vpk",
                                "sourceengine\\content_cstrike_dir.vpk"})
            mount(vpk, "GAME");
        mount("garrysmod", "MOD");
        mount("garrysmod", "GAME");
    }

    // The bytes of a game file, or empty when it is not there.
    std::vector<uint8_t> readFile(const char* name) {
        void* buffer = nullptr;
        const int size = conform::vcall<int>(main_, conform::M_ReadFileEx, name, "GAME", &buffer, false, true, 0, 0, nullptr);
        std::vector<uint8_t> bytes;
        if (size > 0 && buffer) bytes.assign(static_cast<uint8_t*>(buffer), static_cast<uint8_t*>(buffer) + size);
        if (buffer) conform::vcall<void>(main_, kFreeOptimalReadBuffer, buffer);
        return bytes;
    }

    void* object() const { return main_; }

private:
    static constexpr int kFreeOptimalReadBuffer = 86;
    Module module_;
    void* main_ = nullptr;
};

// One datacache DLL, connected and initialised in the launcher's order: VDataCache003, MDLCache004,
// VStudioDataCache005.
class CacheInstance {
public:
    bool load(const std::string& dllPath) {
        if (!module_.load(dllPath, std::string(kGameDir) + "\\bin\\win64")) return false;
        dataCache_ = module_.interfaceNamed(kDataCacheName);
        mdl_ = module_.interfaceNamed(kMdlCacheName);
        studio_ = module_.interfaceNamed(kStudioDataCacheName);
        return dataCache_ && mdl_ && studio_;
    }

    bool connectAndInit() {
        void* const objects[] = {dataCache_, mdl_, studio_};
        for (void* object : objects)
            if (!conform::vcall<bool>(object, appsystem::Connect, reinterpret_cast<void*>(&factoryFunction))) return false;
        for (void* object : objects)
            if (conform::vcall<int>(object, appsystem::Init) != 1) return false;
        return true;
    }

    void shutdownAndDisconnect() {
        void* const objects[] = {studio_, mdl_, dataCache_};
        for (void* object : objects) conform::vcall<void>(object, appsystem::Shutdown);
        for (void* object : objects) conform::vcall<void>(object, appsystem::Disconnect);
    }

    void* mdl() const { return mdl_; }
    void* studio() const { return studio_; }
    void* dataCache() const { return dataCache_; }
    const Module& module() const { return module_; }
    HMODULE handle() const { return module_.handle(); }
    const std::string& error() const { return module_.error(); }

private:
    Module module_;
    void* dataCache_ = nullptr;
    void* mdl_ = nullptr;
    void* studio_ = nullptr;
};

// ---------------------------------------------------------------------------------------------
// The models of a VPK directory file (version 1 or 2): every .mdl under models/, in directory order.

inline std::vector<std::string> listModels(const std::string& dirVpkPath) {
    std::vector<std::string> names;
    FILE* f = std::fopen(dirVpkPath.c_str(), "rb");
    if (!f) return names;
    uint32_t header[3] = {};
    if (std::fread(header, 4, 3, f) != 3 || header[0] != 0x55AA1234u) { std::fclose(f); return names; }
    if (header[1] == 2) std::fseek(f, 4 * 4, SEEK_CUR);   // v2: four more header fields
    std::vector<char> tree(header[2]);
    const bool ok = std::fread(tree.data(), 1, tree.size(), f) == tree.size();
    std::fclose(f);
    if (!ok) return names;

    size_t pos = 0;
    const auto readString = [&]() {
        const size_t start = pos;
        while (pos < tree.size() && tree[pos]) ++pos;
        std::string s(tree.data() + start, pos - start);
        ++pos;
        return s;
    };
    while (pos < tree.size()) {
        const std::string extension = readString();
        if (extension.empty()) break;
        while (pos < tree.size()) {
            const std::string path = readString();
            if (path.empty()) break;
            while (pos < tree.size()) {
                const std::string name = readString();
                if (name.empty()) break;
                uint16_t preload = 0;
                std::memcpy(&preload, tree.data() + pos + 4, 2);
                pos += 18 + preload;   // crc, preload size, archive index, offset, length, terminator, preload bytes
                if (extension == "mdl" && path.compare(0, 6, "models") == 0) names.push_back(path + "/" + name + ".mdl");
            }
        }
    }
    return names;
}

}   // namespace dctest
