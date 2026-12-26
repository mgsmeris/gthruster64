// Offline test of phase 1 of our datacache.dll (docs/datacache-rewrite.md section 6):
//   * the slot tables and our DLL's interface objects (CreateInterface, the three vtables, the IAppSystem slots);
//   * the layouts the engine reads by offset, checked on real .mdl/.vvd files and against the stock DLL's memory;
//   * the recording shim: a scripted scene is recorded from the stock DLL and replayed on a second instance of
//     it through the shim (0 differences), and every result-bearing slot is mutated in turn to prove the
//     harness reports a difference on exactly that slot;
//   * the merge of virtual models and the material names of the headers (dctest_merge.inc).
// It never launches the game and writes no game file.
#include "host.h"
#include "reference_merge.h"
#include "replay.h"
#include "scenario.h"
#include "studio_convert.h"
#include "vvd_fixup.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <thread>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <set>

namespace fs = std::filesystem;
using namespace dctest;
namespace shim = g64dc::shim;
namespace mdl = g64dc::mdl;
namespace dc = g64dc::datacache;
using g64dc::MdlHandle;
using g64dc::DeepContext;
using shim::Mutation;

namespace {

int g_checks = 0;
int g_failures = 0;
bool g_verbose = false;

void expect(bool condition, const char* format, ...) {
    ++g_checks;
    if (condition) return;
    ++g_failures;
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::printf("  FAIL: %s\n", text);
}

void section(const char* title) { std::printf("%s\n", title); }

struct Options {
    size_t models = 120;
    std::string ourDll;      // our datacache.dll
    std::string ourFs;       // our filesystem_stdio.dll, when present
    fs::path scratch;
};

fs::path scratchDirectory() {
    const char* temp = std::getenv("TMP");
    fs::path path = fs::path(temp ? temp : ".") / "g64dc-test";
    fs::create_directories(path);
    return path;
}

// The stock DLL, copied under a new name per use: every copy is a separate image with its own state.
std::string stockCopy(const Options& options, int index) {
    const std::string source = std::string(kGameDir) + "\\bin\\win64\\datacache.dll";
    const fs::path target = options.scratch / ("stock_" + std::to_string(index) + ".dll");
    std::error_code error;
    fs::copy_file(source, target, fs::copy_options::overwrite_existing, error);
    return error ? std::string() : target.string();
}

// ---------------------------------------------------------------------------------------------
// The corpus: a spread of the game's models.

std::vector<std::string> corpusModels(size_t count) {
    std::vector<std::string> all;
    for (const char* vpk : {"garrysmod\\garrysmod_dir.vpk", "sourceengine\\content_hl2_dir.vpk", "sourceengine\\content_cstrike_dir.vpk"}) {
        const std::vector<std::string> names = listModels(std::string(kGameDir) + "\\" + vpk);
        all.insert(all.end(), names.begin(), names.end());
    }
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());

    // Models of known shapes first: old versions, anim blocks, includes, flexes, static props.
    std::vector<std::string> chosen = {
        "models/props_c17/oildrum001.mdl", "models/humans/group01/male_01.mdl", "models/alyx.mdl", "models/airboat.mdl",
        "models/player/group01/male_01.mdl", "models/props_junk/watermelon01.mdl", "models/error.mdl", "models/does/not/exist.mdl",
        "models/combine_soldier.mdl", "models/zombie/classic.mdl", "models/headcrabclassic.mdl", "models/gman.mdl",
    };
    const size_t wanted = std::max(count, chosen.size());
    const size_t step = std::max<size_t>(1, all.size() / std::max<size_t>(1, wanted - chosen.size()));
    for (size_t i = 0; i < all.size() && chosen.size() < wanted; i += step) chosen.push_back(all[i]);
    chosen.resize(std::min(chosen.size(), wanted));
    return chosen;
}

// ---------------------------------------------------------------------------------------------
// A section another module adds. The engine keeps every loaded sound in one, so what is added has to come back.

// The section's client: records what it is told (notification type, client ID) and releases the item unless `refuse`.
struct TestCacheClient {
    struct Notification {
        int type;
        const char* sectionName;
        uintptr_t clientId;
        const void* itemData;
        unsigned itemSize;
    };
    static bool handle(TestCacheClient* self, const Notification* notification) {
        self->told.emplace_back(notification->type, notification->clientId);
        return !self->refuse;
    }
    static bool itemName(TestCacheClient*, uintptr_t, const void*, char*, unsigned) { return false; }

    void** vtable = table;   // first: the object's address is what the cache calls through
    void* table[2] = {reinterpret_cast<void*>(&handle), reinterpret_cast<void*>(&itemName)};
    std::vector<std::pair<int, uintptr_t>> told;
    bool refuse = false;
};

void testCacheSection(void* dataCache) {
    section("our datacache.dll: a section another module adds");
    namespace cs = g64dc::cachesection;
    using Told = std::pair<int, uintptr_t>;
    constexpr int kFlushed = 2, kRemoved = 3;                            // DataCacheNotificationType_t
    constexpr int kRemoveOk = 0, kRemoveNotFound = 1, kRemoveLocked = 2;   // DataCacheRemoveResult_t
    constexpr uintptr_t kWideId = 0x100000001;   // the engine passes object addresses: 64 bits have to survive

    TestCacheClient client;
    void* clientObject = &client;
    const g64dc::DataCacheLimits limits = {1000u, UINT_MAX, 0u, 0u};
    void* added = conform::vcall<void*>(dataCache, dc::AddSection, clientObject, "G64Test", &limits, false);
    expect(added && conform::vcall<void*>(dataCache, dc::FindSection, "G64Test") == added, "AddSection returns the section FindSection finds");
    if (!added) return;
    expect(conform::vcall<void*>(added, cs::GetSharedCache) == dataCache, "the section names the data cache as its shared cache");
    expect(std::string(conform::vcall<const char*>(added, cs::GetName)) == "G64Test", "the section has its name");

    static const char firstBytes[] = "first", secondBytes[] = "second", thirdBytes[] = "third";
    const void* first = firstBytes;
    const void* second = secondBytes;
    const void* third = thirdBytes;
    uintptr_t h1 = 0, h2 = 0, h3 = 0;
    expect(conform::vcall<bool>(added, cs::AddEx, kWideId, first, 400u, 0u, &h1) && h1 != 0, "AddEx adds an item");
    expect(conform::vcall<void*>(added, cs::Get, h1, false) == first, "Get returns the item's data");
    expect(conform::vcall<uintptr_t>(added, cs::Find, kWideId) == h1, "Find returns the handle of a 64-bit client ID");
    expect(conform::vcall<uintptr_t>(added, cs::Find, uintptr_t{1}) == 0, "Find does not match on the low half of a client ID");
    expect(conform::vcall<void*>(added, cs::Lock, h1) == first && conform::vcall<int>(added, cs::GetLockCount, h1) == 1, "Lock returns the data and counts");
    expect(conform::vcall<int>(added, cs::Remove, h1, nullptr, nullptr, false) == kRemoveLocked, "a locked item is not removed");
    expect(conform::vcall<bool>(added, cs::Add, uintptr_t{2}, second, 400u, &h2) && h2 != 0 && h2 != h1, "Add adds a second item");

    // 800 of the section's 1000 bytes are held. A third item needs the oldest unlocked one to go: the second, the first is locked.
    expect(conform::vcall<bool>(added, cs::Add, uintptr_t{3}, third, 400u, &h3), "a third item is added over the section's limit");
    expect(client.told == std::vector<Told>{{kFlushed, 2}}, "the oldest unlocked item was discarded and its client told (%zu told)", client.told.size());
    expect(!conform::vcall<bool>(added, cs::IsPresent, h2) && conform::vcall<void*>(added, cs::Get, h2, false) == nullptr, "a discarded item's handle resolves to nothing");
    expect(conform::vcall<bool>(added, cs::IsPresent, h1) && conform::vcall<void*>(added, cs::GetNoTouch, h3, false) == third, "the locked item and the new one are there");
    g64dc::DataCacheStatus status = {};
    conform::vcall<void>(added, cs::GetStatus, &status, static_cast<g64dc::DataCacheLimits*>(nullptr));
    expect(status.items == 2 && status.bytes == 800 && status.itemsLocked == 1 && status.bytesLocked == 400,
           "the status counts two items, one locked (%u items, %u bytes, %u locked)", status.items, status.bytes, status.itemsLocked);
    const int* unlockCounter = conform::vcall<int*>(added, cs::GetFrameUnlockCounterPtr);
    const int unlocksBefore = *unlockCounter;
    expect(conform::vcall<int>(added, cs::Unlock, h1) == 0 && *unlockCounter == unlocksBefore + 1, "Unlock returns the locks left and counts the unlock");

    expect(conform::vcall<void*>(added, cs::FrameLock, h1) == nullptr && !conform::vcall<bool>(added, cs::IsFrameLocking), "FrameLock outside frame locking returns nothing");
    expect(conform::vcall<int>(added, cs::BeginFrameLocking) == 1 && conform::vcall<bool>(added, cs::IsFrameLocking), "BeginFrameLocking starts frame locking");
    expect(conform::vcall<void*>(added, cs::Get, h1, true) == first && conform::vcall<void*>(added, cs::FrameLock, h1) == first, "a frame-locking Get and FrameLock return the data");
    expect(conform::vcall<int>(added, cs::GetLockCount, h1) == 1, "an item frame-locked twice is locked once");
    expect(conform::vcall<int>(added, cs::EndFrameLocking) == 0 && conform::vcall<int>(added, cs::GetLockCount, h1) == 0, "EndFrameLocking releases the frame locks");

    client.told.clear();
    client.refuse = true;
    expect(conform::vcall<unsigned>(added, cs::Flush, true, true) == 0 && client.told.size() == 2 && conform::vcall<bool>(added, cs::IsPresent, h1),
           "an item its client does not release stays in the cache");
    client.refuse = false;
    client.told.clear();
    const void* data = nullptr;
    unsigned size = 0;
    expect(conform::vcall<int>(added, cs::Remove, h1, &data, &size, true) == kRemoveOk && data == first && size == 400, "Remove hands back the item's data and size");
    expect(client.told == std::vector<Told>{{kRemoved, kWideId}}, "Remove tells the client when asked to");
    expect(conform::vcall<int>(added, cs::Remove, h1, nullptr, nullptr, false) == kRemoveNotFound, "a removed item is not found again");

    client.told.clear();
    conform::vcall<void>(dataCache, dc::RemoveSection, "G64Test", false);
    expect(client.told == std::vector<Told>{{kFlushed, 3}}, "RemoveSection flushes what the section still holds");
    expect(conform::vcall<void*>(dataCache, dc::FindSection, "G64Test") == nullptr, "the removed section is gone");
}

// ---------------------------------------------------------------------------------------------
// Our DLL: the interface objects and their IAppSystem slots.

void testOurDll(const Options& options) {
    section("our datacache.dll: exports and interface objects");
    Module module;
    if (!module.load(options.ourDll, std::string(kGameDir) + "\\bin\\win64")) {
        expect(false, "load %s: %s", options.ourDll.c_str(), module.error().c_str());
        return;
    }
    expect(module.symbol("CreateInterface") != nullptr, "exports CreateInterface");
    expect(module.symbol("cvar") != nullptr, "exports the data symbol cvar");
    const auto* tested = static_cast<const char*>(module.symbol("G64TestedBuilds"));
    expect(tested && std::strstr(tested, " bin\\win64\\datacache.dll\n"), "G64TestedBuilds lists the stock datacache.dll");

    int code = -1;
    void* dataCache = module.interfaceNamed(kDataCacheName);
    void* mdl = module.interfaceNamed(kMdlCacheName);
    void* studio = module.interfaceNamed(kStudioDataCacheName);
    expect(dataCache && mdl && studio, "serves VDataCache003, MDLCache004 and VStudioDataCache005");
    expect(dataCache != mdl && mdl != studio, "the three interfaces are three objects");
    expect(reinterpret_cast<CreateInterfaceFn>(module.symbol("CreateInterface"))("VPrecacheSystem001", &code) == nullptr && code == 1,
           "an unknown name returns null and IFACE_FAILED");
    expect(module.interfaceNamed(kExtensionName) != nullptr, "serves %s", kExtensionName);
    if (!dataCache || !mdl || !studio) return;

    // Connect needs the four interfaces the stock DLL needs, and fails without any of them.
    FileSystemHost files;
    expect(files.load(options.ourFs), "our filesystem_stdio.dll loads: %s", options.ourFs.c_str());
    files.mountGameContent();
    FakeWorld world;
    FakeWorld missing;
    world.setFileSystem(files.object());
    missing.setFileSystem(files.object());
    missing.setWithoutStudioRender(true);
    FakeCvar fakeCvar;
    world.setCvar(fakeCvar.object());
    missing.setCvar(fakeCvar.object());
    activeWorld() = &missing;
    expect(!conform::vcall<bool>(mdl, appsystem::Connect, reinterpret_cast<void*>(&factoryFunction)), "Connect fails without a studio renderer");
    activeWorld() = &world;
    for (void* object : {dataCache, mdl, studio})
        expect(conform::vcall<bool>(object, appsystem::Connect, reinterpret_cast<void*>(&factoryFunction)), "Connect succeeds with the fakes");
    expect(*static_cast<void**>(module.symbol("cvar")) == fakeCvar.object(), "Connect stores the cvar interface in the exported cvar");
    for (void* object : {dataCache, mdl, studio}) expect(conform::vcall<int>(object, appsystem::Init) == 1, "Init returns INIT_OK");
    {
        std::set<std::string> registered;
        for (const RegisteredCommand& c : registeredCommands()) registered.insert(c.name);
        expect(registered.size() == 15, "Connect registers 15 console variables with the engine (%zu)", registered.size());
        for (const char* name : {"mod_load_mesh_async", "mod_load_vcollide_async", "mod_load_anims_async", "datacachesize", "r_rootlod"})
            expect(registered.count(name) == 1, "the variable %s is registered", name);
        registeredCommands().clear();
    }

    for (void* object : {dataCache, mdl, studio}) {
        expect(conform::vcall<void*>(object, appsystem::QueryInterface, kMdlCacheName) == mdl, "QueryInterface(MDLCache004)");
        expect(conform::vcall<void*>(object, appsystem::QueryInterface, kStudioDataCacheName) == studio, "QueryInterface(VStudioDataCache005)");
        // The stock DLL serves its own interface name only from the data cache object.
        expect(conform::vcall<void*>(object, appsystem::QueryInterface, kDataCacheName) == (object == dataCache ? dataCache : nullptr),
               "QueryInterface(VDataCache003)");
        expect(conform::vcall<void*>(object, appsystem::QueryInterface, "Other001") == nullptr, "QueryInterface of an unknown name is null");
    }

    // The slots that need no model: the error model's name, no data for the invalid handle, the loading switches
    // on by default (the stock cache defaults them off).
    const std::string errorName = conform::vcall<const char*>(mdl, mdl::GetModelName, g64dc::kInvalidMdlHandle);
    expect(errorName == "models/error.mdl", "the invalid handle's name is the error model's");
    expect(conform::vcall<void*>(mdl, mdl::GetStudioHdr, g64dc::kInvalidMdlHandle) == nullptr, "no header for the invalid handle");
    expect(conform::vcall<int>(mdl, mdl::GetRef, g64dc::kInvalidMdlHandle) == 0, "no references on the invalid handle");
    for (int type : {1, 2, 3, 5}) expect(conform::vcall<bool>(mdl, mdl::GetAsyncLoad, type), "type %d loads asynchronously by default", type);
    for (int type : {0, 4}) expect(!conform::vcall<bool>(mdl, mdl::GetAsyncLoad, type), "type %d has no asynchronous load", type);
    expect(conform::vcall<void*>(dataCache, dc::FindSection, "ModelData") != nullptr, "the ModelData section exists after Init");
    expect(conform::vcall<void*>(dataCache, dc::FindSection, "NoSuchSection") == nullptr, "an unknown section is null");
    testCacheSection(dataCache);

    for (void* object : {studio, mdl, dataCache}) conform::vcall<void>(object, appsystem::Shutdown);
    for (void* object : {studio, mdl, dataCache}) conform::vcall<void>(object, appsystem::Disconnect);
    expect(*static_cast<void**>(module.symbol("cvar")) == fakeCvar.object(), "the exported cvar outlives Disconnect (stock only writes it in Connect)");
}


// ---------------------------------------------------------------------------------------------
// The stock DLL, loaded offline: two separate images of it over the same fakes and the same file system.

struct StockSetup {
    FakeWorld world;
    FileSystemHost files;
    CacheInstance a;
    CacheInstance b;
    int fakeCvar = 0;
    bool ready = false;

    bool open(const Options& options) {
        activeWorld() = &world;
        world.setCvar(nullptr);
        if (!files.load(options.ourFs)) return false;   // our file system: the data cache reads through its stream resolver
        files.mountGameContent();
        world.setFileSystem(files.object());
        const std::string pathA = stockCopy(options, 1);
        const std::string pathB = stockCopy(options, 2);
        if (pathA.empty() || pathB.empty()) return false;
        if (!a.load(pathA) || !b.load(pathB)) return false;
        ready = a.connectAndInit() && b.connectAndInit();
        return ready;
    }
};

std::vector<std::pair<size_t, size_t>> diffRuns(const uint8_t* x, const uint8_t* y, size_t size) {
    std::vector<std::pair<size_t, size_t>> runs;
    for (size_t i = 0; i < size;) {
        if (x[i] == y[i]) { ++i; continue; }
        size_t j = i;
        while (j < size && x[j] != y[j]) ++j;
        runs.push_back({i, j - i});
        i = j;
    }
    return runs;
}

// Two stock instances loading the same model differ only in process addresses; the offsets where they differ
// are the studiohdr_t fields that hold pointers or handles, and the deep hasher skips them.
std::vector<g64dc::Mask> deriveHeaderMasks(StockSetup& stock, const std::vector<std::string>& names) {
    std::set<size_t> offsets;
    for (const std::string& name : names) {
        MdlHandle ha = conform::vcall<MdlHandle>(stock.a.mdl(), mdl::FindMDL, name.c_str());
        MdlHandle hb = conform::vcall<MdlHandle>(stock.b.mdl(), mdl::FindMDL, name.c_str());
        const uint8_t* x = static_cast<const uint8_t*>(conform::vcall<void*>(stock.a.mdl(), mdl::GetStudioHdr, ha));
        const uint8_t* y = static_cast<const uint8_t*>(conform::vcall<void*>(stock.b.mdl(), mdl::GetStudioHdr, hb));
        if (!x || !y) continue;
        const ByteView hx(x, hdr::Size), hy(y, hdr::Size);
        const int length = hx.i32(hdr::Length);
        if (length != hy.i32(hdr::Length) || length <= 0) continue;
        for (const auto& run : diffRuns(x, y, static_cast<size_t>(length)))
            for (size_t k = 0; k < run.second; ++k) offsets.insert(run.first + k);
    }
    std::vector<g64dc::Mask> masks;
    for (size_t offset : offsets) {
        if (!masks.empty() && masks.back().offset + masks.back().length == offset) ++masks.back().length;
        else masks.push_back({offset, 1});
    }
    return masks;
}


// The in-memory images the stock loader makes, against what our pure conversion functions make from the file.
void testLayouts(StockSetup& stock, const std::vector<std::string>& names) {
    section("layouts: stock memory images against images derived from the files");
    int headers = 0, headerDiffs = 0, vertexFiles = 0, vertexDiffs = 0, missing = 0, errors = 0;
    std::set<std::string> versionsSeen;
    for (const std::string& name : names) {
        const std::vector<uint8_t> file = stock.files.readFile(name.c_str());
        const MdlHandle handle = conform::vcall<MdlHandle>(stock.a.mdl(), mdl::FindMDL, name.c_str());
        const uint8_t* live = static_cast<const uint8_t*>(conform::vcall<void*>(stock.a.mdl(), mdl::GetStudioHdr, handle));
        if (file.empty() || !live) { ++missing; continue; }
        std::vector<uint8_t> expected;
        if (g64dc::buildStudioHeaderImage(file.data(), file.size(), handle, expected) != g64dc::HeaderError::None) { ++errors; continue; }
        const ByteView liveView(live, hdr::Size);
        const size_t length = static_cast<size_t>(liveView.i32(hdr::Length));
        ++headers;
        versionsSeen.insert(std::to_string(ByteView(file.data(), file.size()).i32(hdr::Version)));
        if (length != expected.size() && length != ByteView(expected.data(), expected.size()).u32(hdr::Length)) {
            ++headerDiffs;
            std::printf("    %s: stock length %zu, ours %zu\n", name.c_str(), length, expected.size());
            continue;
        }
        const size_t compared = std::min(length, expected.size());
        const auto runs = diffRuns(live, expected.data(), compared);
        if (!runs.empty()) {
            ++headerDiffs;
            if (headerDiffs <= 8) {
                std::printf("    %s (version %d): %zu differing runs, first at %zu length %zu\n", name.c_str(),
                            ByteView(file.data(), file.size()).i32(hdr::Version), runs.size(), runs[0].first, runs[0].second);
                for (size_t r = 0; r < 3 && r < runs.size(); ++r) {
                    std::printf("      at %zu stock:", runs[r].first);
                    for (size_t k = 0; k < 16 && runs[r].first + k < compared; ++k) std::printf(" %02x", live[runs[r].first + k]);
                    std::printf("\n      at %zu file :", runs[r].first);
                    for (size_t k = 0; k < 16 && runs[r].first + k < compared; ++k) std::printf(" %02x", expected[runs[r].first + k]);
                    std::printf("\n");
                }
            }
        }

        // The flattened vertex file.
        std::string vvdName = name.substr(0, name.size() - 4) + ".vvd";
        const std::vector<uint8_t> vvdFile = stock.files.readFile(vvdName.c_str());
        const uint8_t* liveVertex = static_cast<const uint8_t*>(conform::vcall<void*>(stock.a.mdl(), mdl::GetVertexData, handle));
        if (vvdFile.empty() || !liveVertex) continue;
        std::vector<uint8_t> flat;
        const g64dc::VertexFileError err = g64dc::flattenVertexFile(vvdFile.data(), vvdFile.size(), liveView.i32(hdr::Checksum),
                                                                    liveView.u8(hdr::RootLod), g_dxSupportLevel > 79, flat);
        ++vertexFiles;
        if (err != g64dc::VertexFileError::None) { ++vertexDiffs; std::printf("    %s: flatten failed (%d)\n", vvdName.c_str(), static_cast<int>(err)); continue; }
        if (!diffRuns(liveVertex, flat.data(), flat.size()).empty()) {
            ++vertexDiffs;
            if (vertexDiffs <= 8) std::printf("    %s: flattened image differs from stock (%zu bytes)\n", vvdName.c_str(), flat.size());
        }
    }
    std::printf("  %d headers compared (%d unreadable, %d refused), versions seen:", headers, missing, errors);
    for (const std::string& v : versionsSeen) std::printf(" %s", v.c_str());
    std::printf("\n  %d vertex files compared\n", vertexFiles);
    expect(headers > 20, "enough headers compared (%d)", headers);
    expect(headerDiffs == 0, "stock header images equal the derived ones (%d differ)", headerDiffs);
    expect(vertexDiffs == 0, "stock vertex data equals the flattened file (%d differ)", vertexDiffs);
}



// The console variables and commands the stock DLL registers, seen through a fake ICvar.
void testCvarCensus(const Options& options, StockSetup& stock) {
    section("cvar census of the stock datacache.dll");
    FakeCvar cvar;
    stock.world.setCvar(cvar.object());
    registeredCommands().clear();
    CacheInstance image;
    if (!image.load(stockCopy(options, 900)) || !image.connectAndInit()) {
        expect(false, "stock image for the census did not start");
        stock.world.setCvar(nullptr);
        return;
    }
    stock.world.setCvar(nullptr);
    std::set<std::string> names;
    for (const RegisteredCommand& c : registeredCommands()) {
        names.insert(c.name);
        std::printf("  %-32s flags 0x%08x%s\n", c.name.c_str(), c.flags, c.help.empty() ? "" : "  (has help)");
    }
    g64dc::DataCacheStatus status = {};
    g64dc::DataCacheLimits limits = {};
    conform::vcall<void>(image.dataCache(), g64dc::datacache::GetStatus, &status, &limits);
    const uint32_t* l = reinterpret_cast<const uint32_t*>(&limits);
    const uint32_t* st = reinterpret_cast<const uint32_t*>(&status);
    std::printf("  GetStatus after Init: limits %u %u %u %u, status words %u %u %u %u %u %u\n", l[0], l[1], l[2], l[3], st[0], st[1], st[2], st[3], st[4], st[5]);
    for (const char* section : {"ModelData", "ModelMesh", "AnimBlock", "VCollide", "StudioHdr", "VertexData", "Vertex Data", "Models"})
        std::printf("  section %-12s %s\n", section, conform::vcall<void*>(image.dataCache(), g64dc::datacache::FindSection, section) ? "present" : "absent");
    for (const char* wanted : {"mod_load_mesh_async", "mod_load_vcollide_async", "mod_load_anims_async", "mod_forcedata", "mod_test_not_available",
                               "mod_test_mesh_not_available", "mod_test_verts_not_available", "mod_trace_load", "mod_lock_mdls_on_load",
                               "mod_load_fakestall", "mod_load_showstall", "datacachesize"})
        expect(names.count(wanted) != 0, "stock registers %s", wanted);
}

// A module's executable sections, to tell a vtable slot (a pointer into code) from the data that follows a vtable.
struct CodeRange {
    uintptr_t begin = 0, end = 0;
    bool contains(const void* pointer) const {
        const uintptr_t address = reinterpret_cast<uintptr_t>(pointer);
        return address >= begin && address < end;
    }
};

CodeRange codeRangeOf(HMODULE module) {
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    CodeRange range;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!(sections[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uintptr_t begin = reinterpret_cast<uintptr_t>(base) + sections[i].VirtualAddress;
        range.begin = range.begin ? std::min(range.begin, begin) : begin;
        range.end = std::max(range.end, begin + sections[i].Misc.VirtualSize);
    }
    return range;
}

// The number of consecutive code pointers a vtable starts with.
int vtableSlotCount(void* const* vtable, const CodeRange& code) {
    int count = 0;
    while (code.contains(vtable[count])) ++count;
    return count;
}

// Read-only views of a ConVar object by the offsets the engine uses (gamesdk/convar.h).
struct RawConVar {
    const uint8_t* bytes;
    template <class T>
    T at(size_t offset) const { T value; std::memcpy(&value, bytes + offset, sizeof value); return value; }
    void** vtable() const { return at<void**>(0); }
    void** conVarVtable() const { return at<void**>(0x30); }
    std::string text(size_t pointerOffset) const {
        const char* string = at<const char*>(pointerOffset);
        return string ? string : "";
    }
};

// Our ConVar objects against the stock DLL's: the same vtable lengths, the same field values, the same answers from the
// same slots and the same state after each of the SetValue overloads and the override string (slots 16 and 17 are GMod's).
void testConVarLayout(const Options& options, StockSetup& stock) {
    section("ConVar layout: our objects against the stock datacache.dll's");
    FakeCvar cvar;
    stock.world.setCvar(cvar.object());
    registeredCommands().clear();
    CacheInstance stockImage;
    if (!stockImage.load(stockCopy(options, 901)) || !stockImage.connectAndInit()) {
        expect(false, "stock image for the ConVar test did not start");
        stock.world.setCvar(nullptr);
        return;
    }
    const std::vector<RegisteredCommand> stockObjects = registeredCommands();
    registeredCommands().clear();
    const fs::path copy = options.scratch / "ours_convars.dll";
    std::error_code error;
    fs::copy_file(options.ourDll, copy, fs::copy_options::overwrite_existing, error);
    CacheInstance ours;
    if (error || !ours.load(copy.string()) || !ours.connectAndInit()) {
        expect(false, "our image for the ConVar test did not start");
        stock.world.setCvar(nullptr);
        return;
    }
    const std::vector<RegisteredCommand> ourObjects = registeredCommands();
    stock.world.setCvar(nullptr);

    const CodeRange stockCode = codeRangeOf(stockImage.module().handle());
    const CodeRange ourCode = codeRangeOf(ours.module().handle());
    constexpr int kConVarSlots = 18, kIConVarSlots = 5;
    constexpr int kSlotIsCommand = 1, kSlotIsFlagSet = 2, kSlotGetName = 4, kSlotSetOverride = 16, kSlotGetFlags = 17;
    constexpr int kSetInt = 0, kSetFloat = 1, kSetString = 2;
    constexpr size_t kIConVarOffset = 0x30;
    const std::set<std::string> intentionalDefaults = {"mod_load_vcollide_async", "mod_load_anims_async", "mod_load_mesh_async"};

    int compared = 0;
    for (const RegisteredCommand& wanted : ourObjects) {
        const auto match = std::find_if(stockObjects.begin(), stockObjects.end(), [&](const RegisteredCommand& c) { return c.name == wanted.name; });
        if (match == stockObjects.end()) { expect(false, "the stock DLL registers %s", wanted.name.c_str()); continue; }
        const RawConVar a{static_cast<const uint8_t*>(match->object)}, b{static_cast<const uint8_t*>(wanted.object)};
        void* const stockObject = match->object;
        void* const ourObject = wanted.object;
        ++compared;
        const char* name = wanted.name.c_str();
        expect(vtableSlotCount(a.vtable(), stockCode) == kConVarSlots && vtableSlotCount(b.vtable(), ourCode) == kConVarSlots,
               "%s: ConVar vtable of %d slots in both (stock %d, ours %d)", name, kConVarSlots, vtableSlotCount(a.vtable(), stockCode), vtableSlotCount(b.vtable(), ourCode));
        expect(vtableSlotCount(a.conVarVtable(), stockCode) == kIConVarSlots && vtableSlotCount(b.conVarVtable(), ourCode) == kIConVarSlots,
               "%s: IConVar vtable of %d slots in both", name, kIConVarSlots);
        expect(a.at<const void*>(0x38) == stockObject && b.at<const void*>(0x38) == ourObject, "%s: the parent is the object itself", name);
        expect(a.at<int>(0x28) == b.at<int>(0x28), "%s: flags (stock 0x%x, ours 0x%x)", name, a.at<int>(0x28), b.at<int>(0x28));
        expect(a.text(0x18) == b.text(0x18), "%s: name", name);
        if (!intentionalDefaults.count(wanted.name)) {
            expect(a.text(0x40) == b.text(0x40), "%s: default value (stock '%s', ours '%s')", name, a.text(0x40).c_str(), b.text(0x40).c_str());
            expect(a.text(0x48) == b.text(0x48), "%s: current string", name);
            expect(a.at<int>(0x58) == b.at<int>(0x58) && a.at<float>(0x54) == b.at<float>(0x54), "%s: integer and float value", name);
        }
        if (g_verbose) std::printf("    %s: stock min %d %g max %d %g callback rva %llx\n", name, a.at<bool>(0x5C), a.at<float>(0x60), a.at<bool>(0x64), a.at<float>(0x68), static_cast<unsigned long long>(a.at<uintptr_t>(0x70) ? a.at<uintptr_t>(0x70) - reinterpret_cast<uintptr_t>(stockImage.module().handle()) : 0));
        expect(a.at<bool>(0x5C) == b.at<bool>(0x5C) && a.at<bool>(0x64) == b.at<bool>(0x64), "%s: has-min and has-max", name);
        expect((a.at<void*>(0x70) == nullptr) == (b.at<void*>(0x70) == nullptr), "%s: change callback present in both or neither", name);

        expect(conform::vcall<bool>(stockObject, kSlotIsCommand) == conform::vcall<bool>(ourObject, kSlotIsCommand), "%s: IsCommand", name);
        for (int flag : {0x2, 0x80, 0x4000})
            expect(conform::vcall<bool>(stockObject, kSlotIsFlagSet, flag) == conform::vcall<bool>(ourObject, kSlotIsFlagSet, flag), "%s: IsFlagSet(0x%x)", name, flag);
        expect(std::string(conform::vcall<const char*>(stockObject, kSlotGetName)) == std::string(conform::vcall<const char*>(ourObject, kSlotGetName)), "%s: GetName", name);
        expect(conform::vcall<int>(stockObject, kSlotGetFlags) == conform::vcall<int>(ourObject, kSlotGetFlags), "%s: GetFlags (slot 17)", name);

        // The console changes a variable through the IConVar sub-object at +0x30; the state after each overload must agree.
        void* const stockIConVar = static_cast<uint8_t*>(stockObject) + kIConVarOffset;
        void* const ourIConVar = static_cast<uint8_t*>(ourObject) + kIConVarOffset;
        const auto sameState = [&](const char* step) {
            expect(a.text(0x48) == b.text(0x48) && a.at<int>(0x58) == b.at<int>(0x58) && a.at<float>(0x54) == b.at<float>(0x54),
                   "%s after %s: stock '%s' %d %g, ours '%s' %d %g", name, step, a.text(0x48).c_str(), a.at<int>(0x58), a.at<float>(0x54), b.text(0x48).c_str(),
                   b.at<int>(0x58), b.at<float>(0x54));
        };
        conform::vcall<void>(stockIConVar, kSetInt, 7);
        conform::vcall<void>(ourIConVar, kSetInt, 7);
        sameState("SetValue(int)");
        conform::vcall<void>(stockIConVar, kSetFloat, 2.5f);
        conform::vcall<void>(ourIConVar, kSetFloat, 2.5f);
        sameState("SetValue(float)");
        conform::vcall<void>(stockIConVar, kSetString, "13");
        conform::vcall<void>(ourIConVar, kSetString, "13");
        sameState("SetValue(string)");
        conform::vcall<void>(stockObject, kSlotSetOverride, "9");
        conform::vcall<void>(ourObject, kSlotSetOverride, "9");
        expect(a.text(0x78) == "9" && b.text(0x78) == "9", "%s: SetOverrideString stores the text at +0x78 (stock '%s', ours '%s')", name, a.text(0x78).c_str(), b.text(0x78).c_str());
    }
    expect(compared == 15, "all 15 of our variables exist in the stock DLL and were compared (%d)", compared);
    ours.shutdownAndDisconnect();
    stockImage.shutdownAndDisconnect();
}

// Concurrent use of our cache: the calling thread is the game thread and runs the full mix (loads, touches, flushes, frames);
// three reader threads ask for finished data under a lock, the way the render and physics threads do. Every pointer a reader gets
// back is dereferenced; a flush that frees data while it is locked shows up as a crash or a bad value.
struct StressResult {
    long operations = 0;
    long readerChecks = 0;
    long badValues = 0;
    long badByKind[4] = {};   // header, hardware data, collision set, vertex data
    int handles = 0;
};

StressResult stressCache(void* mdl, const std::vector<std::string>& names, int operations, unsigned seed) {
    using namespace g64dc;
    StressResult result;
    std::vector<MdlHandle> known;
    for (const std::string& name : names) {
        const MdlHandle handle = conform::vcall<MdlHandle>(mdl, mdl::FindMDL, name.c_str());
        if (handle != kInvalidMdlHandle) known.push_back(handle);
    }
    result.handles = static_cast<int>(known.size());
    if (known.empty()) return result;

    std::atomic<bool> stop{false};
    std::atomic<long> checks{0}, bad{0}, badKind[4] = {};
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&, r] {
            std::mt19937 random(seed * 31 + static_cast<unsigned>(r));
            while (!stop.load()) {
                const MdlHandle handle = known[random() % known.size()];
                conform::vcall<void>(mdl, mdl::LockStudioHdr, handle);
                if (const void* header = conform::vcall<void*>(mdl, mdl::GetStudioHdr, handle)) {
                    const ByteView view(header, hdr::Size);
                    if (view.u32(hdr::Length) < hdr::Size) ++bad, ++badKind[0];
                    ++checks;
                }
                if (const auto* hw = static_cast<const StudioHwDataImage*>(conform::vcall<void*>(mdl, mdl::GetHardwareData, handle))) {
                    if (hw->numLods < 1 || hw->numLods > 8 || !hw->lods) ++bad, ++badKind[1];
                    ++checks;
                }
                if (const auto* collide = static_cast<const VCollideImage*>(conform::vcall<void*>(mdl, mdl::GetVCollideEx, handle, false, 1.0f))) {
                    if (collide->solidCount() == 0 || collide->solidCount() > 1024) ++bad, ++badKind[2];
                    ++checks;
                }
                if (const auto* vertexes = static_cast<const uint8_t*>(conform::vcall<void*>(mdl, mdl::GetVertexData, handle))) {
                    if (vertexes[0] == 0 && vertexes[1] == 0 && vertexes[2] == 0 && vertexes[3] == 0) ++bad, ++badKind[3];
                    ++checks;
                }
                conform::vcall<bool>(mdl, mdl::IsDataLoaded, handle, static_cast<int>(random() % kDataTypeCount));
                conform::vcall<void>(mdl, mdl::UnlockStudioHdr, handle);
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        });
    }

    // A stuck operation is reported with its number and kind, then the test ends: a hang must not look like a slow run.
    std::atomic<int> progress{0}, currentOp{-1};
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        int last = -1;
        int quiet = 0;
        while (!finished.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const int now = progress.load();
            quiet = now == last ? quiet + 1 : 0;
            last = now;
            if (quiet >= 20) {
                std::printf("STUCK at operation %d (kind %d)\n", now, currentOp.load());
                std::_Exit(2);
            }
        }
    });
    std::mt19937 random(seed);
    for (int i = 0; i < operations; ++i) {
        progress.store(i);
        const MdlHandle handle = known[random() % known.size()];
        const unsigned op = random() % 14;
        if (g_verbose) std::printf("    op %d: %u on %u\n", i, op, static_cast<unsigned>(handle));
        currentOp.store(static_cast<int>(op));
        switch (op) {
        case 0: case 1: conform::vcall<void*>(mdl, mdl::GetStudioHdr, handle); break;
        case 2: case 3: conform::vcall<void>(mdl, mdl::TouchAllData, handle); break;
        case 4: conform::vcall<void*>(mdl, mdl::GetHardwareData, handle); break;
        case 5: conform::vcall<void*>(mdl, mdl::GetVCollideEx, handle, true, 1.0f); break;
        case 6: conform::vcall<void*>(mdl, mdl::GetVertexData, handle); break;
        case 7: conform::vcall<void*>(mdl, mdl::GetAnimBlock, handle, static_cast<int>(random() % 3)); break;
        case 8: conform::vcall<void>(mdl, mdl::FlushHandle, handle, static_cast<int>(kFlushAll)); break;
        case 9: conform::vcall<void>(mdl, mdl::FinishPendingLoads); break;
        case 10: case 11: conform::vcall<void>(mdl, mdl::MarkFrame); break;
        case 12: conform::vcall<void>(mdl, mdl::AddRef, handle), conform::vcall<void>(mdl, mdl::Release, handle); break;
        default:
            if (random() % 40 == 0) conform::vcall<void>(mdl, mdl::FlushAll, static_cast<int>(kFlushAll));
            break;
        }
        ++result.operations;
    }
    stop.store(true);
    for (std::thread& reader : readers) reader.join();
    finished.store(true);
    watchdog.join();
    conform::vcall<void>(mdl, mdl::FinishPendingLoads);
    result.readerChecks = checks.load();
    result.badValues = bad.load();
    for (int k = 0; k < 4; ++k) result.badByKind[k] = badKind[k].load();
    return result;
}

// Two properties of the cache's bookkeeping, checked on a live image under threads:
//  - animation blocks are fetched on other threads while the game thread flushes the header they belong to and loads it again
//    (the table of blocks is replaced each time; a reader that holds the old one must still find valid memory);
//  - eviction runs when the cache is over its budget although entities hold header locks, and a hardware mesh waits for the end
//    of a BeginLock bracket instead of being freed under it.
void testRaceAndEviction(void* mdlObject, void* dataCacheObject, g64dc::ext::IG64DataCache* extension, const std::vector<std::string>& names) {
    using namespace g64dc;
    section("animation block fetches against header flushes; eviction under header locks");
    std::vector<MdlHandle> all, withBlocks;
    for (const std::string& name : names) {
        const MdlHandle handle = conform::vcall<MdlHandle>(mdlObject, mdl::FindMDL, name.c_str());
        if (handle == kInvalidMdlHandle) continue;
        all.push_back(handle);
        const void* header = conform::vcall<void*>(mdlObject, mdl::GetStudioHdr, handle);
        if (header && ByteView(header, hdr::Size).i32(hdr::NumAnimBlocks) > 0) withBlocks.push_back(handle);
    }
    std::printf("  %zu models, %zu with animation blocks\n", all.size(), withBlocks.size());
    expect(!withBlocks.empty(), "the corpus has models with animation blocks");

    if (!withBlocks.empty()) {
        std::atomic<bool> stop{false};
        std::atomic<long> fetched{0}, found{0};
        std::vector<std::thread> workers;
        for (int w = 0; w < 4; ++w) {
            workers.emplace_back([&, w] {
                std::mt19937 random(static_cast<unsigned>(w) + 77u);
                while (!stop.load()) {
                    const MdlHandle handle = withBlocks[random() % withBlocks.size()];
                    const auto* block = static_cast<const volatile uint8_t*>(conform::vcall<void*>(mdlObject, mdl::GetAnimBlock, handle, static_cast<int>(random() % 4)));
                    ++fetched;
                    if (block) {
                        uint8_t sink = 0;
                        for (int i = 0; i < 16; ++i) sink = static_cast<uint8_t>(sink + block[i]);   // dereferenced: a freed block shows up here
                        ++found;
                    }
                }
            });
        }
        std::mt19937 random(5);
        for (int round = 0; round < 3000; ++round) {
            const MdlHandle handle = withBlocks[random() % withBlocks.size()];
            conform::vcall<void*>(mdlObject, mdl::GetStudioHdr, handle);
            conform::vcall<void*>(mdlObject, mdl::GetAnimBlock, handle, static_cast<int>(random() % 4));
            conform::vcall<void>(mdlObject, mdl::FinishPendingLoads);   // the blocks become ready for the threads before the next flush
            if (round % 4 == 3) conform::vcall<void>(mdlObject, mdl::FlushHandle, handle, static_cast<int>(kFlushAll));
            if (round % 3 == 0) conform::vcall<void>(mdlObject, mdl::MarkFrame);
        }
        stop.store(true);
        for (std::thread& worker : workers) worker.join();
        conform::vcall<void>(mdlObject, mdl::FinishPendingLoads);
        std::printf("  %ld animation block fetches on 4 threads, %ld returned data\n", fetched.load(), found.load());
        expect(found.load() > 0, "the threads got animation block data while the headers were flushed and read again");
    }

    // Eviction: a budget far below what the models need, headers locked the way entities lock them.
    conform::vcall<void>(mdlObject, mdl::FlushAll, static_cast<int>(kFlushAll));
    conform::vcall<void>(dataCacheObject, dc::SetSize, 1 << 20);
    std::vector<MdlHandle> locked;
    for (size_t i = 0; i < all.size() && locked.size() < 24; ++i) {
        if (conform::vcall<void*>(mdlObject, mdl::LockStudioHdr, all[i])) locked.push_back(all[i]);
    }
    expect(!locked.empty(), "header locks are held (%zu)", locked.size());
    for (const MdlHandle handle : all) {
        conform::vcall<void>(mdlObject, mdl::TouchAllData, handle);
        conform::vcall<void>(mdlObject, mdl::MarkFrame);
    }
    conform::vcall<void>(mdlObject, mdl::FinishPendingLoads);
    ext::DcStats before = {};
    extension->GetStats(&before);
    for (int frame = 0; frame < 8; ++frame) conform::vcall<void>(mdlObject, mdl::MarkFrame);
    ext::DcStats after = {};
    extension->GetStats(&after);
    std::printf("  with %zu header locks held: evictions %llu -> %llu, mesh %llu bytes, animation blocks %llu bytes (budget 1 MiB)\n", locked.size(),
                static_cast<unsigned long long>(before.evictions), static_cast<unsigned long long>(after.evictions),
                static_cast<unsigned long long>(after.bytesModelMesh), static_cast<unsigned long long>(after.bytesAnimBlock));
    expect(after.evictions > 0, "eviction ran with header locks held");
    expect(after.bytesModelMesh + after.bytesAnimBlock <= (1u << 20), "eviction brought the cache within its budget (%llu bytes)", static_cast<unsigned long long>(after.bytesModelMesh + after.bytesAnimBlock));

    // Inside a bracket the hardware meshes stay; the end of the bracket evicts.
    for (const MdlHandle handle : all) conform::vcall<void>(mdlObject, mdl::TouchAllData, handle);
    conform::vcall<void>(mdlObject, mdl::FinishPendingLoads);
    conform::vcall<void>(mdlObject, mdl::BeginLock);
    ext::DcStats inside0 = {};
    extension->GetStats(&inside0);
    for (int frame = 0; frame < 8; ++frame) conform::vcall<void>(mdlObject, mdl::MarkFrame);
    ext::DcStats inside1 = {};
    extension->GetStats(&inside1);
    conform::vcall<void>(mdlObject, mdl::EndLock);
    ext::DcStats ended = {};
    extension->GetStats(&ended);
    std::printf("  bracket: mesh %llu bytes inside, %llu after EndLock\n", static_cast<unsigned long long>(inside1.bytesModelMesh),
                static_cast<unsigned long long>(ended.bytesModelMesh));
    expect(inside1.bytesModelMesh >= inside0.bytesModelMesh, "no hardware mesh was freed inside a BeginLock bracket");
    expect(ended.bytesModelMesh <= inside1.bytesModelMesh, "the end of the bracket does not grow the cache");

    for (const MdlHandle handle : locked) conform::vcall<void>(mdlObject, mdl::UnlockStudioHdr, handle);
    conform::vcall<void>(dataCacheObject, dc::SetSize, 64 << 20);
}
// Scenes that ask the stock DLL one question each, recorded on a stock image and replayed on a second one and on ours
// in both modes. The renderer refuses the models whose checksum is odd, so the rule for refused hardware data is
// exercised; the collision scene meets every model both before and after the models it includes.
int g_ruleRefused, g_ruleAccepted;

bool refuseOddChecksum(const void* studioHdr, const void*) {
    const bool refuse = (g64dc::ByteView(studioHdr, g64dc::hdr::Size).i32(g64dc::hdr::Checksum) & 1) != 0;
    ++(refuse ? g_ruleRefused : g_ruleAccepted);
    return refuse;
}

void testRuleScenes(const Options& options, const DeepContext& context, const std::vector<std::string>& names, int& imageCounter) {
    section("stock rules: hardware data refused by the renderer, collision sets counted as loaded");
    g_ruleRefused = g_ruleAccepted = 0;
    g_loadModelRefuses = &refuseOddChecksum;
    const fs::path tracePath = options.scratch / "dc_rules.gtrace";
    {
        CacheInstance record;
        if (!record.load(stockCopy(options, imageCounter++))) { expect(false, "stock image for the rule scene: %s", record.error().c_str()); g_loadModelRefuses = nullptr; return; }
        conform::Writer writer;
        writer.openFile(tracePath.string().c_str());
        shim::Proxies proxies(&writer, &context);
        shim::NotifyProxy* notify = proxies.wrapNotify(nullptr);
        CacheClient client;
        Targets targets{proxies.wrapMdl(record.mdl()), proxies.wrapStudio(record.studio()), proxies.wrapDataCache(record.dataCache()), notify, client.object()};
        scene::rules(targets, reinterpret_cast<void*>(&factoryFunction), names);
        writer.close();
        std::printf("  recorded %llu calls\n", static_cast<unsigned long long>(writer.count()));
    }
    conform::Trace trace;
    expect(trace.loadFile(tracePath.string().c_str()), "the rule trace reads back: %s", trace.error.c_str());
    std::printf("  the renderer was asked for %d models while recording: %d refused, %d accepted\n", g_ruleRefused + g_ruleAccepted, g_ruleRefused, g_ruleAccepted);
    expect(g_ruleRefused > 0 && g_ruleAccepted > 0, "the rule scene meets both refused and accepted models");
    const auto replayWith = [&](const std::string& dll, bool settle, const char* label) {
        CacheInstance image;
        if (!image.load(dll)) { expect(false, "%s: image did not load: %s", label, image.error().c_str()); return; }
        shim::Proxies proxies(nullptr, &context);
        shim::NotifyProxy* notify = proxies.wrapNotify(nullptr);
        CacheClient client;
        shim::Replayer replayer(proxies.wrapMdl(image.mdl()), proxies.wrapStudio(image.studio()), proxies.wrapDataCache(image.dataCache()), notify,
                                {reinterpret_cast<void*>(&factoryFunction), client.object()});
        if (settle) replayer.settleAsynchronousLoads();
        replayer.run(trace);
        std::printf("  %s: replayed %llu calls, %zu differences\n", label, static_cast<unsigned long long>(replayer.calls()), replayer.mismatches().size());
        for (size_t i = 0; i < replayer.mismatches().size() && i < 8; ++i) {
            const shim::Mismatch& m = replayer.mismatches()[i];
            std::printf("    DIFF #%llu iface %d slot %d: %s\n", static_cast<unsigned long long>(m.seq), m.iface, m.slot, m.detail.c_str());
        }
        expect(replayer.mismatches().empty(), "the rule scene replays with 0 differences: %s", label);
    };
    replayWith(stockCopy(options, imageCounter++), false, "second stock image");
    for (const char* mode : {"synchronous", "asynchronous"}) {
        _putenv_s("G64_DC_MODE", mode[0] == 's' ? "0" : "");
        const fs::path copy = options.scratch / ("ours_rules_" + std::to_string(imageCounter++) + ".dll");
        std::error_code error;
        fs::copy_file(options.ourDll, copy, fs::copy_options::overwrite_existing, error);
        if (error) { expect(false, "copying our DLL: %s", error.message().c_str()); continue; }
        replayWith(copy.string(), true, mode[0] == 's' ? "our DLL, synchronous" : "our DLL, asynchronous");
    }
    _putenv_s("G64_DC_MODE", "");
    g_loadModelRefuses = nullptr;
}

// ---------------------------------------------------------------------------------------------
// The hand-off to our studio renderer and material system, the warm list, the budget and the scaled sets, on our DLL
// with the fakes of those modules.

struct OurImage {
    CacheInstance image;
    g64dc::ext::IG64DataCache* extension = nullptr;
    void* mdl() { return image.mdl(); }
};

bool bringUp(const Options& options, int& counter, OurImage& ours, const char* mode) {
    _putenv_s("G64_DC_MODE", mode);
    const fs::path copy = options.scratch / ("ours_ext_" + std::to_string(counter++) + ".dll");
    std::error_code error;
    fs::copy_file(options.ourDll, copy, fs::copy_options::overwrite_existing, error);
    if (error || !ours.image.load(copy.string()) || !ours.image.connectAndInit()) return false;
    ours.extension = static_cast<g64dc::ext::IG64DataCache*>(ours.image.module().interfaceNamed(g64dc::ext::kDataCacheName));
    return ours.extension != nullptr;
}

void settleAll(OurImage& ours, int frames) {
    conform::vcall<void>(ours.mdl(), mdl::FinishPendingLoads);
    for (int i = 0; i < frames; ++i) conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
}

void testExtensions(const Options& options, StockSetup& stock, const std::vector<std::string>& names, int& counter) {
    section("our datacache.dll: studio render hand-off, material prefetch, budget, warm list, scaled sets");
    const size_t count = std::min<size_t>(names.size(), 40);
    const auto handlesOf = [&](OurImage& ours, size_t from, size_t to) {
        std::vector<MdlHandle> handles;
        for (size_t i = from; i < to; ++i) handles.push_back(conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, names[i].c_str()));
        return handles;
    };

    // Without the extensions: the reference answer per model for the hardware getter.
    std::vector<bool> hasMesh;
    {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage plain;
        if (!bringUp(options, counter, plain, "")) { expect(false, "our DLL did not come up"); return; }
        // What the renderer is told of the files it is given: the .vtx's last byte lies inside its allocation, the header's length is right.
        static g64dc::ext::IG64DataCache* asked;
        static int answered, wrong;
        asked = plain.extension;
        answered = wrong = 0;
        g_loadModelRefuses = [](const void* studioHdr, const void* vtx) {
            g64dc::ext::IG64DataCache::FileSizes sizes;
            asked->GetFileSizes(studioHdr, vtx, &sizes);
            ++answered;
            wrong += sizes.vtx < vtx::VerifySize || sizes.header < static_cast<size_t>(ByteView(studioHdr, hdr::Size).i32(hdr::Length));
            asked->GetFileSizes(studioHdr, studioHdr, &sizes);
            wrong += sizes.vtx != 0;
            return false;
        };
        for (MdlHandle h : handlesOf(plain, 0, count)) {
            conform::vcall<void>(plain.mdl(), mdl::TouchAllData, h);
            conform::vcall<void>(plain.mdl(), mdl::FinishPendingLoads);
            hasMesh.push_back(conform::vcall<void*>(plain.mdl(), mdl::GetHardwareData, h) != nullptr);
        }
        g_loadModelRefuses = nullptr;
        expect(answered > 0 && wrong == 0, "the renderer learns the sizes of the files it loads (%d models, %d wrong)", answered, wrong);
        plain.image.shutdownAndDisconnect();
    }

    // The studio renderer's two-step build.
    {
        FakeStudioExt studioExt;
        FakeMaterialExt materialExt;
        stock.world.setExtensions(&studioExt, &materialExt);
        OurImage ours;
        if (!bringUp(options, counter, ours, "")) { expect(false, "our DLL did not come up with the extensions"); return; }
        const std::vector<MdlHandle> handles = handlesOf(ours, 0, count);
        int nullAtFirst = 0;
        for (MdlHandle h : handles) {
            conform::vcall<void>(ours.mdl(), mdl::TouchAllData, h);
            if (!conform::vcall<void*>(ours.mdl(), mdl::GetHardwareData, h)) ++nullAtFirst;
        }
        expect(nullAtFirst > 0, "a hardware getter answers null while its mesh is being built (%d of %zu)", nullAtFirst, count);
        settleAll(ours, 3);
        int differing = 0;
        for (size_t i = 0; i < count; ++i)
            if ((conform::vcall<void*>(ours.mdl(), mdl::GetHardwareData, handles[i]) != nullptr) != hasMesh[i]) ++differing;
        expect(differing == 0, "after FinishPendingLoads the same models have hardware data as without the extension (%d differ)", differing);
        expect(studioExt.prepared > 0 && studioExt.finished > 0 && studioExt.prepared == studioExt.finished + studioExt.failed + studioExt.cancelled,
               "every build that was prepared finished, failed or was cancelled (prepared %d, finished %d, failed %d, cancelled %d)", studioExt.prepared,
               studioExt.finished, studioExt.failed, studioExt.cancelled);

        // Builds that never finish end with the flush of their hardware data.
        studioExt.neverFinish = true;
        const int preparedBefore = studioExt.prepared, cancelledBefore = studioExt.cancelled;
        std::vector<MdlHandle> tried;
        for (size_t i = count; i < names.size() && studioExt.prepared == preparedBefore; ++i) {
            const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, names[i].c_str());
            tried.push_back(h);
            conform::vcall<void>(ours.mdl(), mdl::TouchAllData, h);
            for (int wait = 0; wait < 400 && studioExt.prepared == preparedBefore; ++wait) {
                conform::vcall<void>(ours.mdl(), mdl::MarkFrame);
                Sleep(5);
            }
        }
        expect(studioExt.prepared > preparedBefore, "a model with a pending build was found for the cancel test");
        for (MdlHandle h : tried) conform::vcall<void>(ours.mdl(), mdl::FlushHandle, h, static_cast<int>(g64dc::kFlushStudioHwData));
        expect(studioExt.cancelled - cancelledBefore == studioExt.prepared - preparedBefore,
               "flushing the hardware data of models with pending builds cancels each build (prepared %d, cancelled %d)", studioExt.prepared - preparedBefore,
               studioExt.cancelled - cancelledBefore);
        studioExt.neverFinish = false;
        settleAll(ours, 3);

        // A build that fails leaves no hardware data.
        studioExt.failAll = true;
        MdlHandle failing = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, names[0].c_str());
        conform::vcall<void>(ours.mdl(), mdl::FlushHandle, failing, static_cast<int>(g64dc::kFlushStudioHwData));
        conform::vcall<void>(ours.mdl(), mdl::TouchAllData, failing);
        settleAll(ours, 3);
        if (hasMesh[0]) expect(conform::vcall<void*>(ours.mdl(), mdl::GetHardwareData, failing) == nullptr, "a failed build leaves the getter at null");
        studioExt.failAll = false;

        // The material system hears about every material of every header.
        const g64dc::ext::DcStats* none = nullptr;
        (void)none;
        g64dc::ext::DcStats stats;
        ours.extension->GetStats(&stats);
        materialExt.waitFor(static_cast<size_t>(stats.materialsPrefetched));
        const size_t asked = materialExt.asked().size();
        expect(stats.materialsPrefetched == asked && asked > 0, "materials were prefetched for the headers (%zu names)", asked);
        expect(stats.buildsFinished == static_cast<uint64_t>(studioExt.finished + studioExt.failed), "the statistics count the finished builds (%llu)", static_cast<unsigned long long>(stats.buildsFinished));
        ours.image.shutdownAndDisconnect();
    }

    // The names found for a known model resolve to material files.
    {
        FakeMaterialExt materialExt;
        stock.world.setExtensions(nullptr, &materialExt);
        OurImage ours;
        if (bringUp(options, counter, ours, "")) {
            const MdlHandle drum = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, "models/props_c17/oildrum001.mdl");
            conform::vcall<void*>(ours.mdl(), mdl::GetStudioHdr, drum);
            g64dc::ext::DcStats stats;
            ours.extension->GetStats(&stats);
            materialExt.waitFor(static_cast<size_t>(stats.materialsPrefetched));
            const std::vector<std::string> asked = materialExt.asked();
            int resolved = 0;
            for (const std::string& name : asked)
                if (!stock.files.readFile(("materials/" + name + ".vmt").c_str()).empty()) ++resolved;
            expect(!asked.empty() && resolved == static_cast<int>(asked.size()), "oildrum001: %zu material names, %d resolve to a .vmt on disk", asked.size(), resolved);
            ours.image.shutdownAndDisconnect();
        }
    }

    // The budget.
    {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (bringUp(options, counter, ours, "")) {
            constexpr int kTinyCache = 64 << 10;
            conform::vcall<void>(ours.image.dataCache(), dc::SetSize, kTinyCache);
            const std::vector<MdlHandle> handles = handlesOf(ours, 0, count);
            conform::vcall<void>(ours.mdl(), mdl::BeginLock);
            for (MdlHandle h : handles) conform::vcall<void>(ours.mdl(), mdl::TouchAllData, h);
            settleAll(ours, 6);
            g64dc::ext::DcStats locked;
            ours.extension->GetStats(&locked);
            expect(locked.evictions == 0, "nothing is evicted while a lock is held (%llu)", static_cast<unsigned long long>(locked.evictions));
            conform::vcall<void>(ours.mdl(), mdl::EndLock);
            settleAll(ours, 6);
            g64dc::ext::DcStats unlocked;
            ours.extension->GetStats(&unlocked);
            std::printf("  budget %d bytes: %llu evictions, mesh bytes %llu -> %llu\n", kTinyCache, static_cast<unsigned long long>(unlocked.evictions),
                        static_cast<unsigned long long>(locked.bytesModelMesh), static_cast<unsigned long long>(unlocked.bytesModelMesh));
            expect(unlocked.evictions > 0, "over the budget, unused data is evicted once the lock is gone");
            expect(unlocked.bytesModelMesh + unlocked.bytesAnimBlock <= static_cast<uint64_t>(kTinyCache) || unlocked.evictions >= locked.evictions,
                   "the accounted bytes fall to the budget");
            int again = 0;
            for (size_t i = 0; i < handles.size(); ++i) {
                conform::vcall<void>(ours.mdl(), mdl::TouchAllData, handles[i]);
                conform::vcall<void>(ours.mdl(), mdl::FinishPendingLoads);
                if ((conform::vcall<void*>(ours.mdl(), mdl::GetHardwareData, handles[i]) != nullptr) == hasMesh[i]) ++again;
            }
            expect(again == static_cast<int>(handles.size()), "evicted data is loaded again when it is asked for (%d of %zu agree)", again, handles.size());
            ours.image.shutdownAndDisconnect();
        }
    }

    // The warm list: the first load of a map records the models, the second reads them ahead.
    {
        stock.world.setExtensions(nullptr, nullptr);
        const fs::path directory = options.scratch / "modeluse";
        std::error_code error;
        fs::remove_all(directory, error);
        const size_t listed = std::min<size_t>(count, 30);
        uint64_t firstHeaderReads = 0;
        {
            OurImage first;
            if (!bringUp(options, counter, first, "")) { expect(false, "our DLL did not come up for the warm list"); return; }
            first.extension->SetWarmListDirectory(directory.string().c_str());
            first.extension->SetMapName("G64 Test/Map");
            conform::vcall<void>(first.mdl(), mdl::BeginMapLoad);
            for (MdlHandle h : handlesOf(first, 0, listed)) conform::vcall<void*>(first.mdl(), mdl::GetStudioHdr, h);
            conform::vcall<void>(first.mdl(), mdl::EndMapLoad);
            g64dc::ext::DcStats stats;
            first.extension->GetStats(&stats);
            firstHeaderReads = stats.d1.count;
            first.image.shutdownAndDisconnect();
        }
        size_t lines = 0;
        {
            std::ifstream file(directory / "g64_test_map.gmu");
            std::string line;
            while (std::getline(file, line)) ++lines;
        }
        // The models the headers include are asked for too, so the list holds at least the ones the scene asked for.
        expect(lines >= listed + 1, "the warm list of the map has a header line and at least %zu models (%zu lines)", listed, lines);
        OurImage second;
        if (bringUp(options, counter, second, "")) {
            second.extension->SetWarmListDirectory(directory.string().c_str());
            second.extension->SetMapName("G64 Test/Map");
            conform::vcall<void>(second.mdl(), mdl::BeginMapLoad);
            for (int i = 0; i < 20; ++i) conform::vcall<void>(second.mdl(), mdl::MarkFrame);
            expect(second.extension->WaitIdle(30000), "the read-ahead of the warm list ends");
            for (MdlHandle h : handlesOf(second, 0, listed)) conform::vcall<void*>(second.mdl(), mdl::GetStudioHdr, h);
            conform::vcall<void>(second.mdl(), mdl::EndMapLoad);
            g64dc::ext::DcStats stats;
            second.extension->GetStats(&stats);
            std::printf("  warm list: header reads by the engine's own requests %llu then %llu, %llu models read ahead, %llu used\n",
                        static_cast<unsigned long long>(firstHeaderReads), static_cast<unsigned long long>(stats.d1.count),
                        static_cast<unsigned long long>(stats.prefetchRequested), static_cast<unsigned long long>(stats.prefetchUsed));
            expect(firstHeaderReads >= listed && stats.d1.count == 0, "the second load of the map waits for no header (%llu then %llu)",
                   static_cast<unsigned long long>(firstHeaderReads), static_cast<unsigned long long>(stats.d1.count));
            expect(stats.prefetchRequested == lines - 1 && stats.prefetchUsed >= listed, "every model of the list was read ahead and the %zu the scene asked for were used (%llu, %llu)", listed,
                   static_cast<unsigned long long>(stats.prefetchRequested), static_cast<unsigned long long>(stats.prefetchUsed));
            second.image.shutdownAndDisconnect();
        }
    }

    // Scaled sets: one copy per scale, all unloaded with the model's set.
    {
        stock.world.setExtensions(nullptr, nullptr);
        OurImage ours;
        if (bringUp(options, counter, ours, "")) {
            MdlHandle model = g64dc::kInvalidMdlHandle;
            for (const std::string& name : names) {
                const MdlHandle h = conform::vcall<MdlHandle>(ours.mdl(), mdl::FindMDL, name.c_str());
                if (conform::vcall<void*>(ours.mdl(), mdl::GetVCollide, h)) { model = h; break; }
            }
            expect(model != g64dc::kInvalidMdlHandle, "a model with a collision set was found");
            if (model != g64dc::kInvalidMdlHandle) {
                void* const loaded = conform::vcall<void*>(ours.mdl(), mdl::GetVCollide, model);
                void* const twice = conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, model, true, 2.0f);
                const int queries = g_scaleQueries;
                void* const again = conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, model, true, 2.0f);
                expect(twice != nullptr && twice != loaded && again == twice, "a scale makes one copy and finds it again");
                expect(g_scaleQueries == queries, "the second request of a scale rebuilds nothing");
                expect(conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, model, true, 1.0f) == loaded && conform::vcall<void*>(ours.mdl(), mdl::GetVCollideEx, model, true, -1.0f) == loaded,
                       "a scale of 1 or less than 0 is the loaded set");
                int plain = 0, scaled = 0;
                conform::vcall<bool>(ours.mdl(), mdl::GetVCollideSize, model, &scaled);
                (void)plain;
                const int unloadsBefore = g_vcollideUnloads;
                conform::vcall<void>(ours.mdl(), mdl::FlushHandle, model, static_cast<int>(g64dc::kFlushVCollide));
                expect(g_vcollideUnloads == unloadsBefore + 2, "flushing the set unloads the set and its copy (%d)", g_vcollideUnloads - unloadsBefore);
                int after = -1;
                expect(!conform::vcall<bool>(ours.mdl(), mdl::GetVCollideSize, model, &after) && after == 0, "an unloaded set measures nothing");
            }
            ours.image.shutdownAndDisconnect();
        }
    }
    stock.world.setExtensions(nullptr, nullptr);
    _putenv_s("G64_DC_MODE", "");
}

#include "dctest_merge.inc"
#include "dctest_builds.inc"

void testStockScene(const Options& options) {
    section("stock datacache.dll: loaded offline, recorded through the shim, replayed on a second image");
    StockSetup stock;
    if (!stock.open(options)) {
        expect(false, "the stock DLL did not load and initialise offline (%s %s)", stock.a.error().c_str(), stock.b.error().c_str());
        return;
    }
    std::printf("  stock datacache.dll loaded twice (separate images) and initialised against the fakes\n");

    const std::vector<std::string> names = corpusModels(options.models);
    testCvarCensus(options, stock);
    testConVarLayout(options, stock);
    testLayouts(stock, names);
    const std::vector<g64dc::Mask> masks = deriveHeaderMasks(stock, names);
    std::printf("  %zu models, %zu header byte runs differ between two stock images (process addresses)\n", names.size(), masks.size());
    if (g_verbose)
        for (const auto& m : masks) std::printf("    header offset %zu length %zu\n", m.offset, m.length);

    DeepContext context;
    context.solidHash = &hashFakeSolid;
    context.studioHdrMasks = masks.data();
    context.studioHdrMaskCount = masks.size();

    // The recording runs on an image no other call has touched: a model's reference count and loaded state are part of what is recorded.
    int imageCounter = 100;
    CacheInstance recordImage;
    if (!recordImage.load(stockCopy(options, imageCounter++))) std::printf("  cannot load a fresh stock image: %s\n", recordImage.error().c_str());
    const fs::path tracePath = options.scratch / "dc.gtrace";
    {
        conform::Writer writer;
        writer.openFile(tracePath.string().c_str());
        shim::Proxies proxies(&writer, &context);
        shim::NotifyProxy* notify = proxies.wrapNotify(nullptr);
        CacheClient client;
        Targets targets{proxies.wrapMdl(recordImage.mdl()), proxies.wrapStudio(recordImage.studio()), proxies.wrapDataCache(recordImage.dataCache()), notify,
                        client.object()};
        scene::run(targets, reinterpret_cast<void*>(&factoryFunction), names);
        writer.close();
        std::printf("  recorded %llu calls\n", static_cast<unsigned long long>(writer.count()));
    }
    conform::Trace trace;
    expect(trace.loadFile(tracePath.string().c_str()), "the trace reads back: %s", trace.error.c_str());
    std::printf("  trace: %zu records\n", trace.recs.size());
    expect(g_trapCalls == 0, "the fakes were never called on a slot they do not provide (%d)", g_trapCalls);

    // Replay on image B.
    int remaining = 0;   // mutations the replay did not get to apply
    const auto replayOn = [&](const Mutation& mutation) {
        // A fresh stock image per replay: a mutated result (a wrong handle) corrupts the state of the image it ran on.
        CacheInstance image;
        if (!image.load(stockCopy(options, imageCounter++))) std::printf("  cannot load a fresh stock image: %s\n", image.error().c_str());
        shim::Proxies proxies(nullptr, &context);
        proxies.setMutation(mutation);
        shim::NotifyProxy* notify = proxies.wrapNotify(nullptr);
        CacheClient client;
        shim::Replayer replayer(proxies.wrapMdl(image.mdl()), proxies.wrapStudio(image.studio()), proxies.wrapDataCache(image.dataCache()),
                                notify, {reinterpret_cast<void*>(&factoryFunction), client.object()});
        replayer.run(trace);
        remaining = proxies.mutation()->remaining;
        return replayer;
    };
    {
        const shim::Replayer plain = replayOn(Mutation{});
        shim::g_dumpReplay = false;
        std::printf("  replayed %llu calls on the second image, %zu differences\n", static_cast<unsigned long long>(plain.calls()),
                    plain.mismatches().size());
        for (size_t i = 0; i < plain.mismatches().size() && i < 12; ++i) {
            const shim::Mismatch& m = plain.mismatches()[i];
            std::printf("    DIFF #%llu iface %d slot %d: %s\n", static_cast<unsigned long long>(m.seq), m.iface, m.slot, m.detail.c_str());
        }
        expect(plain.mismatches().empty(), "the recording replays on a second stock image with 0 differences");

        // Every slot of the three interfaces except the ones the scene must not call is exercised.
        int uncovered = 0;
        const struct { int iface; int count; const char* (*name)(int); } faces[] = {
            {shim::kIfaceMdl, kMdlCacheSlotCount, &mdlSlotName}, {shim::kIfaceStudio, kStudioDataCacheSlotCount, &studioSlotName},
            {shim::kIfaceDataCache, kDataCacheSlotCount, &dataCacheSlotName}};
        for (const auto& face : faces)
            for (int slot = 0; slot < face.count; ++slot)
                if (plain.callsOf(face.iface, slot) == 0) {
                    ++uncovered;
                    std::printf("    not called by the scene: iface %d slot %d %s\n", face.iface, slot, face.name(slot));
                }
        expect(uncovered == 1, "the scene calls every slot but DataCache SetOptions (%d not called)", uncovered);
    }

    // Our DLL on the same scene. Each pass runs a fresh copy of it (it keeps process-wide state); the settled replay
    // compares everything but the slots changed on purpose, with notifications per handle.
    section("our datacache.dll: the stock scene, settled");
    for (const char* mode : {"synchronous (no job core)", "asynchronous (job core)"}) {
        _putenv_s("G64_DC_MODE", mode[0] == 's' ? "0" : "");
        const fs::path copy = options.scratch / ("ours_" + std::to_string(imageCounter) + ".dll");
        std::error_code error;
        fs::copy_file(options.ourDll, copy, fs::copy_options::overwrite_existing, error);
        CacheInstance image;
        if (error || !image.load(copy.string())) {
            expect(false, "our datacache.dll did not load: %s", image.error().c_str());
            continue;
        }
        ++imageCounter;
        shim::Proxies proxies(nullptr, &context);
        shim::NotifyProxy* notify = proxies.wrapNotify(nullptr);
        CacheClient client;
        shim::Replayer replayer(proxies.wrapMdl(image.mdl()), proxies.wrapStudio(image.studio()), proxies.wrapDataCache(image.dataCache()), notify,
                                {reinterpret_cast<void*>(&factoryFunction), client.object()});
        replayer.settleAsynchronousLoads();
        replayer.run(trace);
        std::printf("  %s: replayed %llu calls, %zu differences\n", mode, static_cast<unsigned long long>(replayer.calls()), replayer.mismatches().size());
        for (size_t i = 0; i < replayer.mismatches().size() && i < 12; ++i) {
            const shim::Mismatch& m = replayer.mismatches()[i];
            std::printf("    DIFF #%llu iface %d slot %d: %s\n", static_cast<unsigned long long>(m.seq), m.iface, m.slot, m.detail.c_str());
        }
        expect(replayer.mismatches().empty(), "the stock scene replays on our DLL, %s, with 0 differences", mode);
        if (mode[0] == 'a') {
            // The replay ended with Shutdown: the stress runs on a fresh image brought up the way the engine does.
            const fs::path stressCopy = options.scratch / ("stress_" + std::to_string(imageCounter) + ".dll");
            fs::copy_file(options.ourDll, stressCopy, fs::copy_options::overwrite_existing, error);
            CacheInstance stress;
            if (error || !stress.load(stressCopy.string())) {
                expect(false, "our datacache.dll did not load for the stress test: %s", stress.error().c_str());
                continue;
            }
            ++imageCounter;
            CacheClient stressClient;
            void* const objects[] = {stress.dataCache(), stress.mdl(), stress.studio()};
            bool up = true;
            for (void* object : objects) up = conform::vcall<bool>(object, appsystem::Connect, reinterpret_cast<void*>(&factoryFunction)) && up;
            for (void* object : objects) up = conform::vcall<int>(object, appsystem::Init) == 1 && up;
            expect(up, "the stress image connects and initialises");
            if (up) {
                for (unsigned seed : {1u, 2u, 3u}) {
                    const StressResult result = stressCache(stress.mdl(), names, 4000, seed);
                    std::printf("  stress seed %u: %ld operations on %d models, %ld reader checks\n", seed, result.operations, result.handles, result.readerChecks);
                    expect(result.badValues == 0, "stress seed %u: readers saw no bad value (header %ld, hardware %ld, collision %ld, vertex %ld)", seed,
                           result.badByKind[0], result.badByKind[1], result.badByKind[2], result.badByKind[3]);
                }
                testRaceAndEviction(stress.mdl(), stress.dataCache(), static_cast<g64dc::ext::IG64DataCache*>(stress.module().interfaceNamed(g64dc::ext::kDataCacheName)), names);
                conform::vcall<void>(stress.mdl(), mdl::FlushAll, static_cast<int>(kFlushAll));
                expect(!conform::vcall<bool>(stress.mdl(), mdl::IsDataLoaded, 0, 1), "after FlushAll nothing is loaded");
            }
            for (void* object : objects) conform::vcall<void>(object, appsystem::Shutdown);
            for (void* object : objects) conform::vcall<void>(object, appsystem::Disconnect);
        }
    }
    _putenv_s("G64_DC_MODE", "");

    testRuleScenes(options, context, names, imageCounter);
    testExtensions(options, stock, names, imageCounter);
    merge::test(options, stock, imageCounter);
    builds::test(options, stock, names, imageCounter);

    // Self test of the harness: each result-bearing slot is mutated in turn on the replay side; the first
    // difference must be reported on that slot.
    section("self test: mutated results are reported on their own slot");
    {
        shim::Replayer baseline = replayOn(Mutation{});
        int mutated = 0, notApplicable = 0, wrongSlot = 0, undetected = 0;
        const struct { int iface; int count; } faces[] = {{shim::kIfaceMdl, kMdlCacheSlotCount}, {shim::kIfaceStudio, kStudioDataCacheSlotCount},
                                                           {shim::kIfaceDataCache, kDataCacheSlotCount}};
        for (const auto& face : faces) {
            for (int slot = 0; slot < face.count; ++slot) {
                if (baseline.callsOf(face.iface, slot) == 0) continue;
                const shim::Replayer r = replayOn(Mutation{face.iface, slot, 1});
                if (remaining != 0) { ++notApplicable; continue; }
                ++mutated;
                if (r.mismatches().empty()) {
                    ++undetected;
                    std::printf("    iface %d slot %d: mutation not detected\n", face.iface, slot);
                } else if (r.mismatches().front().iface != face.iface || r.mismatches().front().slot != slot) {
                    ++wrongSlot;
                    std::printf("    iface %d slot %d: first difference on iface %d slot %d\n", face.iface, slot, r.mismatches().front().iface,
                                r.mismatches().front().slot);
                }
            }
        }
        std::printf("  %d slots mutated, %d have no result to mutate\n", mutated, notApplicable);
        expect(undetected == 0, "every mutation is detected (%d were not)", undetected);
        expect(wrongSlot == 0, "every mutation is reported on its own slot (%d were not)", wrongSlot);
    }
}

}   // namespace

// A crash in a replayed DLL is reported with its module and offset, to find the line in the PDB.
LONG WINAPI reportCrash(EXCEPTION_POINTERS* info) {
    HMODULE module = nullptr;
    char name[MAX_PATH] = {};
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCSTR>(info->ExceptionRecord->ExceptionAddress), &module);
    GetModuleFileNameA(module, name, MAX_PATH);
    std::printf("CRASH %08lx at %s + 0x%llx\n", info->ExceptionRecord->ExceptionCode, name,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress) - reinterpret_cast<uintptr_t>(module)));
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(&reportCrash);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Options options;
    options.scratch = scratchDirectory();
    const fs::path exeDir = fs::absolute(fs::path(argv[0])).parent_path();
    options.ourDll = (exeDir / "dc" / "datacache.dll").string();
    options.ourFs = (exeDir / "fs" / "filesystem_stdio.dll").string();
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-v") g_verbose = true;
        else if (arg == "--trace") dctest::g_traceScene = true;
        else if (arg == "--trace-replay") shim::g_traceReplay = true;
        else if (arg == "--dump") shim::g_dumpReplay = true;
        else if (arg == "--models" && i + 1 < argc) options.models = static_cast<size_t>(std::atoi(argv[++i]));
    }

    LoadLibraryA((exeDir / "gthruster64_core.dll").string().c_str());   // the job core our DLL finds by module name
    LoadLibraryA((exeDir / "g64stream.dll").string().c_str());          // the stream every copy of our DLLs shares
    testOurDll(options);
    testStockScene(options);
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
