// The Addon workshop layer compared with the stock object (main slot 114) against a fake Steam. The fake replaces the exports of
// steam_api64.dll (their code is overwritten with a jump), so the stock DLL and ours reach the same recording interfaces; the game
// interface and the notifier are recording fakes as well. The stock object and ours must make the same calls, in the same order, with
// the same arguments, and leave the same subscription lists behind. Nothing is written to the game folder: the files the tasks touch
// live in a generated tree that is put in front of the MOD and GAME paths, and the scenario is skipped when the game folder holds
// files that the tasks would move or remove.
#include "fstest_subsystem_calls.inc"

// A CCallbackBase of steam_api.h: the layout and the vtable order the DLLs' own callbacks have.
struct SteamCallback {
    virtual void Run(void* parameter) = 0;
    virtual void Run(void* parameter, bool ioFailure, uint64_t call) = 0;
    virtual int GetCallbackSizeBytes() = 0;
    uint8_t flags;
    int callbackId;
};

constexpr uint64_t kFakeQueryHandle = 0x77, kFakeQueryCall = 0x500;
constexpr int kQueryCompletedId = 3401, kDownloadResultId = 3406;

struct FakeWorkshopItem {
    uint64_t id;
    uint32_t state;
    const char* title;
    uint32_t type;
    uint32_t consumerApp;
    uint32_t created;
    bool banned;
};

class FakeSteamWorld {
public:
    CallLog log;
    FakeObject ugc{"UGC", log}, user{"User", log}, utils{"Utils", log}, game{"Game", log}, host{"ScriptHost", log}, notifier{"Notifier", log};
    std::vector<FakeWorkshopItem> items;
    std::vector<uint64_t> subscribed;
    std::string installRoot;
    std::map<uint64_t, SteamCallback*> callResults;
    std::map<int, SteamCallback*> callbacks;
    std::vector<uint64_t> downloads;
    std::string gameFolder;
    std::string legacyContainer;   // the file GetItemInstallInfo reports for item 777001

    FakeSteamWorld() {
        ugc.answer(74, "", [this](const uint64_t*) { return static_cast<uint64_t>(subscribed.size()); });
        ugc.answer(75, "", [this](const uint64_t* arguments) {
            auto* ids = reinterpret_cast<uint64_t*>(arguments[0]);
            const size_t capacity = static_cast<uint32_t>(arguments[1]);
            for (size_t at = 0; at < subscribed.size() && at < capacity; ++at) ids[at] = subscribed[at];
            return static_cast<uint64_t>(std::min(subscribed.size(), capacity));
        });
        ugc.answer(76, "q", [this](const uint64_t* arguments) { return static_cast<uint64_t>(stateOf(arguments[0])); });
        ugc.answer(77, "q", [this](const uint64_t* arguments) {
            const FakeWorkshopItem* item = find(arguments[0]);
            if (!item || !(item->state & 4)) return uint64_t{0};
            const bool legacy = arguments[0] == 777001 || arguments[0] == 777002;
            std::error_code error;
            *reinterpret_cast<uint64_t*>(arguments[1]) = legacy ? fs::file_size(legacyContainer, error) : 1234;
            const std::string folder = legacy ? legacyContainer : installRoot + "/ws" + std::to_string(arguments[0]);
            std::memcpy(reinterpret_cast<char*>(arguments[2]), folder.c_str(), folder.size() + 1);
            return uint64_t{1};
        });
        ugc.answer(3, "", [this](const uint64_t* arguments) {
            std::string ids;
            for (uint32_t at = 0; at < static_cast<uint32_t>(arguments[1]); ++at) ids += " " + std::to_string(reinterpret_cast<const uint64_t*>(arguments[0])[at]);
            log.add("  query for" + ids);
            return kFakeQueryHandle;
        });
        ugc.answer(4, "q", [](const uint64_t*) { return kFakeQueryCall; });
        ugc.answer(5, "qi", [this](const uint64_t* arguments) {
            const uint32_t index = static_cast<uint32_t>(arguments[1]);
            if (index >= subscribed.size()) return uint64_t{0};
            fillDetails(reinterpret_cast<char*>(arguments[2]), *find(subscribed[index]));
            return uint64_t{1};
        });
        ugc.slot(21, "q", 1);
        ugc.answer(79, "qb", [this](const uint64_t* arguments) {
            downloads.push_back(arguments[0]);
            return uint64_t{1};
        });
        ugc.slot(78, "q", 0);
        user.slot(1, "", 1);
        utils.slot(9, "", 4000);
        game.answer(1, "", [this](const uint64_t*) { return reinterpret_cast<uint64_t>(gameFolder.c_str()); });
        game.slot(2, "", 0);
        game.slot(7, "", reinterpret_cast<uint64_t>(host.pointer()));
        game.slot(15, "", reinterpret_cast<uint64_t>(ugc.pointer()));
        host.slot(8, "sis");
        notifier.slot(0, "").slot(1, "qqs").slot(2, "q").slot(3, "").slot(4, "qqs").slot(5, "qqs").slot(6, "ii").slot(7, "ii").slot(8, "s").slot(9, "");
    }

    const FakeWorkshopItem* find(uint64_t id) const {
        for (const FakeWorkshopItem& item : items)
            if (item.id == id) return &item;
        return nullptr;
    }
    // Items the table does not know are installed addons, so that nothing in the game's cache folder looks unused.
    uint32_t stateOf(uint64_t id) const {
        const FakeWorkshopItem* item = find(id);
        return item ? item->state : 5;
    }
    void fillDetails(char* out, const FakeWorkshopItem& item) const {
        std::memset(out, 0, 0x2638);
        *reinterpret_cast<uint64_t*>(out) = item.id;
        *reinterpret_cast<int32_t*>(out + 8) = 1;
        *reinterpret_cast<uint32_t*>(out + 0xc) = item.type;
        *reinterpret_cast<uint32_t*>(out + 0x10) = item.consumerApp;
        *reinterpret_cast<uint32_t*>(out + 0x14) = item.consumerApp;
        std::strncpy(out + 0x18, item.title, 128);
        *reinterpret_cast<uint32_t*>(out + 0x1fe8) = item.created;
        *reinterpret_cast<uint32_t*>(out + 0x1fec) = item.created + 5;
        out[0x1ff8] = item.banned;
    }
};

inline FakeSteamWorld*& steamWorld() {
    static FakeSteamWorld* world = nullptr;
    return world;
}

namespace fake_steam {
void* contextInit(void* data) {
    struct Slot {
        void (*initialise)(void*);
        uintptr_t counter;
        void* pointer;
    };
    Slot* const slot = static_cast<Slot*>(data);
    if (!slot->pointer) slot->initialise(&slot->pointer);
    return &slot->pointer;
}
void* findInterface(int, const char* version) {
    FakeSteamWorld& world = *steamWorld();
    const std::string name = version;
    if (name.rfind("STEAMUGC_INTERFACE_VERSION", 0) == 0) return world.ugc.pointer();
    if (name.rfind("SteamUser", 0) == 0) return world.user.pointer();
    if (name.rfind("SteamUtils", 0) == 0) return world.utils.pointer();
    return nullptr;
}
int currentUser() { return 1; }
void registerCallback(SteamCallback* callback, int id) {
    steamWorld()->log.add("  steam: RegisterCallback " + std::to_string(id));
    callback->flags |= 1;
    callback->callbackId = id;
    steamWorld()->callbacks[id] = callback;
}
void unregisterCallback(SteamCallback* callback) {
    steamWorld()->log.add("  steam: UnregisterCallback " + std::to_string(callback->callbackId));
    callback->flags &= ~1;
    steamWorld()->callbacks.erase(callback->callbackId);
}
void registerCallResult(SteamCallback* callback, uint64_t call) {
    steamWorld()->log.add("  steam: RegisterCallResult " + hexOf(call));
    callback->flags |= 2;
    steamWorld()->callResults[call] = callback;
}
void unregisterCallResult(SteamCallback* callback, uint64_t call) {
    steamWorld()->log.add("  steam: UnregisterCallResult " + hexOf(call));
    callback->flags &= ~2;
    steamWorld()->callResults.erase(call);
}
}   // namespace fake_steam

// Overwrites the start of an exported function with a jump to `target` and remembers the original bytes.
class ExportPatch {
public:
    ExportPatch(HMODULE module, const char* name, void* target) {
        address_ = reinterpret_cast<unsigned char*>(GetProcAddress(module, name));
        if (!address_) return;
        DWORD old;
        VirtualProtect(address_, sizeof saved_, PAGE_EXECUTE_READWRITE, &old);
        std::memcpy(saved_, address_, sizeof saved_);
        const unsigned char jump[6] = {0xff, 0x25, 0, 0, 0, 0};
        std::memcpy(address_, jump, sizeof jump);
        std::memcpy(address_ + sizeof jump, &target, sizeof target);
        FlushInstructionCache(GetCurrentProcess(), address_, sizeof saved_);
    }
    ~ExportPatch() {
        if (!address_) return;
        std::memcpy(address_, saved_, sizeof saved_);
        FlushInstructionCache(GetCurrentProcess(), address_, sizeof saved_);
    }
    ExportPatch(const ExportPatch&) = delete;
    ExportPatch& operator=(const ExportPatch&) = delete;
    bool applied() const { return address_ != nullptr; }

private:
    unsigned char* address_ = nullptr;
    unsigned char saved_[14] = {};
};

inline std::string describeSubscribed(const AddonObjectView& view) {
    std::string result;
    for (const char* node : view.nodes(0x48)) {
        result += addonNodeText(node, 0x10) + "|" + addonNodeText(node, 0x30) + "|" + addonNodeText(node, 0x50) + "|" + addonNodeText(node, 0x70) + "|" +
                  std::to_string(*reinterpret_cast<const uint64_t*>(node + 0x98)) + "|" + std::to_string(*reinterpret_cast<const uint32_t*>(node + 0x90)) + "|";
        for (const size_t flag : {size_t{0xc4}, size_t{0xc5}, size_t{0xc6}, size_t{0xc7}, size_t{0xc8}}) result += static_cast<char>('0' + node[flag]);
        result += "\n";
    }
    for (const char* node : view.nodes(0x68))
        result += "item " + addonNodeText(node, 0x10) + "|" + addonNodeText(node, 0x30) + "|" + std::to_string(*reinterpret_cast<const uint64_t*>(node + 0x58)) + "|" +
                  std::to_string(node[0x68]) + "|" + std::to_string(node[0x69]) + "\n";
    return result;
}

// What the queue does until it is idle: the fake Steam answers the details query and the downloads like the real one, one event per step.
inline int pumpUntilIdle(const AddonObjectView& addon, FakeSteamWorld& world) {
    int steps = 0;
    for (; steps < 4000 && !addon.call<bool>(20); ++steps) {
        addon.call<void>(9);
        Sleep(1);   // the readers and extractors of a download run on threads
        const auto query = world.callResults.find(kFakeQueryCall);
        if (query != world.callResults.end()) {
            struct {
                uint64_t handle;
                int32_t result;
                uint32_t returned, total;
                bool cached;
            } completed = {kFakeQueryHandle, 1, static_cast<uint32_t>(world.subscribed.size()), static_cast<uint32_t>(world.subscribed.size()), false};
            SteamCallback* const callback = query->second;
            world.callResults.erase(query);
            callback->Run(&completed, false, kFakeQueryCall);
        } else if (!world.downloads.empty() && world.callbacks.count(kDownloadResultId)) {
            const uint64_t id = world.downloads.front();
            world.downloads.erase(world.downloads.begin());
            for (FakeWorkshopItem& item : world.items)
                if (item.id == id) item.state |= 4;
            struct {
                uint32_t app;
                uint32_t pad;
                uint64_t file;
                int32_t result;
            } finished = {4000, 0, id, 1};
            world.callbacks[kDownloadResultId]->Run(&finished);
        }
    }
    return steps;
}

inline bool realFolderHoldsFilesTheTasksMove(const fs::path& install) {
    std::error_code error;
    for (const char* folder : {"garrysmod/addons"})
        for (const fs::directory_entry& entry : fs::directory_iterator(install / folder, error))
            if (entry.path().extension() == ".gma" && entry.path().stem().string().find('_') != std::string::npos) return true;
    for (const fs::directory_entry& entry : fs::directory_iterator(install / "garrysmod/cache/workshop", error)) {
        const std::string stem = entry.path().stem().string();
        if (entry.path().extension() == ".gma" && (stem.empty() || stem.find_first_not_of("0123456789") != std::string::npos)) return true;
    }
    return false;
}

void compareAddonSteam(const SubsystemContext& context) {
    section("Addon workshop layer compared with the stock object (fake Steam)");
    if (realFolderHoldsFilesTheTasksMove(context.install)) {
        leaveOut(Needs::OptionalData, "the workshop tasks: the game folder holds addons they would move or remove");
        return;
    }
    const HMODULE steamModule = GetModuleHandleA("steam_api64.dll");
    if (!steamModule) {
        leaveOut(Needs::OptionalData, "the workshop tasks: steam_api64.dll is not loaded");
        return;
    }

    const fs::path folder = fs::temp_directory_path() / ("g64addonsteam" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(folder / "ws111");
    writeFile(folder / "ws111" / "readme.txt", "x");
    fs::create_directories(folder / "ws444");
    writeFile(folder / "ws444" / "a.gms", "x");
    fs::create_directories(folder / "ws555");
    writeFile(folder / "ws555" / "b.dupe", "x");
    fs::create_directories(folder / "ws666");
    writeFile(folder / "ws666" / "c.gma", "x");
    writeFile(folder / "ws666" / "d.dem", "x");
    fs::create_directories(folder / "cache" / "workshop");

    static FakeSteamWorld world;
    steamWorld() = &world;
    world.installRoot = lowerCase(folder.string());
    world.gameFolder = world.installRoot;
    world.items = {
        {111, 5, "Alpha", 0, 4000, 1700000000, false},   {222, 1, "Beta", 0, 4000, 1700000100, false},   {333, 3, "Gamma", 0, 4000, 1700000200, false},
        {444, 5, "Saves", 0, 4000, 1700000300, false},   {555, 5, "Dupes", 0, 4000, 1700000400, false},  {666, 5, "Mixed", 0, 4000, 1700000500, false},
        {777, 1, "Banned", 0, 4000, 1700000600, true},   {888, 1, "Maps", 1, 4000, 1700000700, false},   {999, 1, "", 0, 4000, 1700000800, false},
        {1010, 1, "Other game", 0, 440, 1700000900, false}, {1111, 3, "Too new", 0, 4000, 1800000000, false},
    };

    void* const stockObject = context.stockApi.callMain<void*>(slot::GetAddonSystem);
    void* const oursObject = context.oursApi.callMain<void*>(slot::GetAddonSystem);
    const AddonObjectView stock{static_cast<void**>(stockObject)};
    const AddonObjectView ours{static_cast<void**>(oursObject)};
    const Api* const apis[] = {&context.stockApi, &context.oursApi};
    const AddonObjectView* const views[] = {&stock, &ours};

    std::vector<FakeWorkshopItem> initialItems = world.items;
    struct Run {
        std::vector<std::string> lines;
        std::string subscribed;
        std::vector<std::string> strings;
    };
    // Runs `scenario` on one object with the fakes connected, and keeps what it did.
    const auto run = [&](size_t index, auto&& scenario) {
        Run result;
        world.log.clear();
        world.callResults.clear();
        world.callbacks.clear();
        world.downloads.clear();
        world.items = initialItems;
        apis[index]->callMain<void>(slot::SetGlobal113, world.game.pointer());
        views[index]->call<void>(10, world.notifier.pointer());
        scenario(*views[index], index, result);
        views[index]->call<void>(10, static_cast<void*>(nullptr));
        apis[index]->callMain<void>(slot::SetGlobal113, static_cast<void*>(nullptr));
        result.lines = world.log.lines;
        result.subscribed = describeSubscribed(*views[index]);
        return result;
    };
    const auto compare = [&](const char* what, auto&& scenario, bool oursFirst = false) {
        printf("  %s\n", what);
        fflush(stdout);
        // The stock DLL keeps the files it unpacks open, so a scenario that unpacks runs on ours first.
        Run fromOurs = oursFirst ? run(1, scenario) : Run();
        const Run fromStock = run(0, scenario);
        fflush(stdout);
        if (!oursFirst) fromOurs = run(1, scenario);
        fflush(stdout);
        const auto sameId = [](std::string& text) {
            for (const auto& [from, to] : {std::pair<const char*, const char*>{"0xbdb2a", "0xbdb29"}, {"777002", "777001"}})
                for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at)) text.replace(at, std::strlen(from), to);
        };
        for (std::string& line : fromOurs.lines) sameId(line);
        sameId(fromOurs.subscribed);
        if (const char* dump = getenv("G64_DUMP")) {
            std::ofstream(std::string(dump) + "\\stock_" + what + ".txt") << [&] { std::string all; for (const auto& line : fromStock.lines) all += line + "\n"; return all; }() << fromStock.subscribed;
            std::ofstream(std::string(dump) + "\\ours_" + what + ".txt") << [&] { std::string all; for (const auto& line : fromOurs.lines) all += line + "\n"; return all; }() << fromOurs.subscribed;
        }
        // Progress reports repeat once per poll, and the number of polls depends on thread timing.
        const auto collapsed = [](const std::vector<std::string>& lines) {
            std::vector<std::string> result;
            for (const std::string& line : lines)
                if (result.empty() || line != result.back() || line.rfind("Notifier[5]", 0) != 0) result.push_back(line);
            return result;
        };
        CallLog stockLog, oursLog;
        stockLog.lines = collapsed(fromStock.lines);
        oursLog.lines = collapsed(fromOurs.lines);
        expectSameCalls(stockLog, oursLog, std::string("AddonSteam: ") + what + ": the same calls");
        expectText(fromOurs.subscribed, fromStock.subscribed, std::string("AddonSteam: ") + what + ": the same lists");
        if (std::strcmp(what, "a legacy download") == 0)
            for (const std::string& line : fromOurs.strings) printf("    %s\n", line.c_str());
        expect(fromStock.strings == fromOurs.strings, std::string("AddonSteam: ") + what + ": the same results");
        if (fromStock.strings != fromOurs.strings)
            for (size_t at = 0; at < std::min(fromStock.strings.size(), fromOurs.strings.size()); ++at)
                if (fromStock.strings[at] != fromOurs.strings[at]) printf("    result %zu stock: \"%s\" ours: \"%s\"\n", at, fromStock.strings[at].c_str(), fromOurs.strings[at].c_str());
        return std::pair<const Run&, const Run&>(fromStock, fromOurs);
    };

    const std::vector<std::unique_ptr<ExportPatch>> patches = [&] {
        std::vector<std::unique_ptr<ExportPatch>> list;
        const std::pair<const char*, void*> exports[] = {
            {"SteamInternal_ContextInit", reinterpret_cast<void*>(&fake_steam::contextInit)},
            {"SteamInternal_FindOrCreateUserInterface", reinterpret_cast<void*>(&fake_steam::findInterface)},
            {"SteamAPI_GetHSteamUser", reinterpret_cast<void*>(&fake_steam::currentUser)},
            {"SteamAPI_RegisterCallback", reinterpret_cast<void*>(&fake_steam::registerCallback)},
            {"SteamAPI_UnregisterCallback", reinterpret_cast<void*>(&fake_steam::unregisterCallback)},
            {"SteamAPI_RegisterCallResult", reinterpret_cast<void*>(&fake_steam::registerCallResult)},
            {"SteamAPI_UnregisterCallResult", reinterpret_cast<void*>(&fake_steam::unregisterCallResult)},
        };
        for (const auto& [name, target] : exports) list.push_back(std::make_unique<ExportPatch>(steamModule, name, target));
        return list;
    }();
    for (const auto& patch : patches) expect(patch->applied(), "AddonSteam: the Steam exports can be replaced");
    for (const Api* api : apis) {
        api->addSearchPath(folder.string(), "MOD", AddType::ToHead);
        api->addSearchPath(folder.string(), "GAME", AddType::ToHead);
    }

    // The whole start of a session: slot 8 queues the tasks, slot 9 runs them while the fake Steam answers.
    world.subscribed = {111, 222, 333, 444, 555, 666};
    const auto start = [&](const AddonObjectView& view, size_t, Run&) {
        view.call<void>(8, static_cast<const char*>(""), false);
        pumpUntilIdle(view, world);
    };
    compare("slots 8 and 9 with a logged-in user", start);
    world.user.setResult(1, 0);
    compare("slots 8 and 9 without a logged-in user", start);
    world.user.setResult(1, 1);
    world.subscribed = {};
    compare("slots 8 and 9 without subscriptions", start);

    // Slot 27: the Steam state of an item becomes a subscription or an entry of the list of items that are not addons.
    for (const FakeWorkshopItem& extra : {FakeWorkshopItem{1212, 4, "Unsubscribed", 0, 4000, 1700001000, false}})
        world.items.push_back(extra);
    initialItems = world.items;
    compare("slot 27", [&](const AddonObjectView& view, size_t, Run&) {
        for (const uint64_t id : {uint64_t{111}, uint64_t{222}, uint64_t{333}, uint64_t{444}, uint64_t{555}, uint64_t{666}, uint64_t{1212}, uint64_t{424242}})
            view.call<void>(27, id);
    });

    // Slot 19: why a workshop item cannot be used.
    compare("slot 19", [&](const AddonObjectView& view, size_t, Run& result) {
        for (const FakeWorkshopItem& item : world.items) {
            alignas(16) char details[0x2638];
            world.fillDetails(details, item);
            alignas(16) char buffer[sizeof(std::string)] = {};
            view.call<void*>(19, static_cast<void*>(buffer), static_cast<const void*>(details));
            result.strings.push_back(std::to_string(item.id) + ": " + reinterpret_cast<const std::string*>(buffer)->c_str());
        }
    });

    // Slot 16: the first file of an installed item that an addon list can offer.
    compare("slot 16", [&](const AddonObjectView& view, size_t, Run& result) {
        for (const uint64_t id : {uint64_t{111}, uint64_t{222}, uint64_t{444}, uint64_t{555}, uint64_t{666}})
            for (const bool addonsOnly : {false, true}) {
                alignas(16) char buffer[sizeof(std::string)] = {};
                view.call<void*>(16, static_cast<void*>(buffer), id, addonsOnly);
                result.strings.push_back(std::to_string(id) + (addonsOnly ? " gma: " : " any: ") + reinterpret_cast<const std::string*>(buffer)->c_str());
            }
    });

    // Slot 15: the cache folder loses what no installed item owns.
    compare("slot 15", [&](const AddonObjectView& view, size_t, Run& result) {
        writeFile(folder / "cache" / "workshop" / "bogus.gma", "x");
        writeFile(folder / "cache" / "workshop" / "424242.gma", "x");
        view.call<void>(15);
        pumpUntilIdle(view, world);
        // Which folder a removal reaches depends on the write target of the MOD path ID, which differs between the two file systems when
        // several MOD paths are set (the game has one); only the numbered file, which both keep, is checked.
        result.strings.push_back(std::string("numbered ") + (fs::exists(folder / "cache" / "workshop" / "424242.gma") ? "kept" : "removed"));
        fs::remove(folder / "cache" / "workshop" / "bogus.gma");
        fs::remove(folder / "cache" / "workshop" / "424242.gma");
    });

    // A legacy workshop item: the installed container is unpacked into cache/workshop. The real container of a subscribed addon is
    // read, never changed.
    const fs::path content = context.install.parent_path().parent_path() / "workshop" / "content" / "4000" / "1092550507";
    fs::path container;
    std::error_code error;
    for (const fs::directory_entry& entry : fs::directory_iterator(content, error))
        if (entry.path().filename().string().find("_legacy.bin") != std::string::npos) container = entry.path();
    if (container.empty()) {
        leaveOut(Needs::OptionalData, "the legacy download: no installed legacy item in the workshop folder");
    } else {
        world.items = {{777001, 7, "Legacy", 0, 4000, 1500000000, false}, {777002, 7, "Legacy", 0, 4000, 1500000000, false}};
        initialItems = world.items;
        world.legacyContainer = container.string();
        // The stock DLL keeps the file it unpacked open, so the second object unpacks the same container under another id; the id is
        // written the same in both logs below.
        fs::path output;
        compare("a legacy download", [&](const AddonObjectView& view, size_t index, Run& result) {
            world.subscribed = {777001 + index};
            output = folder / "cache" / "workshop" / (std::to_string(777001 + index) + ".gma");
            fs::remove(output, error);
            view.call<void>(8, static_cast<const char*>(""), false);
            pumpUntilIdle(view, world);
            std::string content_bytes;
            if (std::ifstream file(output, std::ios::binary); file) content_bytes.assign(std::istreambuf_iterator<char>(file), {});
            result.strings.push_back("size " + std::to_string(content_bytes.size()));
            result.strings.push_back("hash " + std::to_string(std::hash<std::string>()(content_bytes)));
            fs::remove(output, error);
        }, true);
    }

    world.subscribed = {};

    // Leave both objects as a fresh start: nothing mounted, no subscriptions, no details, nothing pending, and the paths of this section
    // gone. The nodes of the lists are not freed (they belong to the DLL that made them).
    for (size_t index = 0; index < 2; ++index) {
        views[index]->call<void>(0);
        for (const size_t offset : {size_t{0x48}, size_t{0x58}, size_t{0x68}}) {
            char* const list = reinterpret_cast<char*>(views[index]->object) + offset;
            char** const head = *reinterpret_cast<char***>(list);
            head[0] = head[1] = reinterpret_cast<char*>(head);
            reinterpret_cast<size_t*>(list)[1] = 0;
        }
        reinterpret_cast<char*>(views[index]->object)[0xc0] = 0;
        apis[index]->callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "MOD");
        apis[index]->callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "GAME");
    }
    closeCachedFolders();
    fs::remove_all(folder, error);
    steamWorld() = nullptr;
}
