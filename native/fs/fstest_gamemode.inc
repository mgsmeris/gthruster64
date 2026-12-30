// The gamemode and legacy addon objects compared with the stock objects (main slots 115 and 117) on the real game folder. A generated
// tree with addons and a gamemode is put in front of the MOD and GAME paths of both DLLs; the game folder is only read. The stock
// objects get a console system and a game interface that answer every question (see fstest_subsystem_calls.inc).
#include "fstest_subsystem_calls.inc"

struct GamemodeRecord {
    bool exists = false;
    bool menuSystem = false;
    std::string title, name, maps, base, category;
    uint64_t workshopId = 0;
    bool operator==(const GamemodeRecord&) const = default;
};

// The record behind a pointer the Find and GetCurrentInfo slots return (and in the list nodes, 0x10 behind the links).
GamemodeRecord readGamemodeRecord(const char* info) {
    GamemodeRecord record;
    record.exists = info[0] != 0;
    record.menuSystem = info[1] != 0;
    record.title = stringAt(info, 0x08);
    record.name = stringAt(info, 0x28);
    record.maps = stringAt(info, 0x48);
    record.base = stringAt(info, 0x68);
    record.category = stringAt(info, 0x88);
    record.workshopId = *reinterpret_cast<const uint64_t*>(info + 0xa8);
    return record;
}

std::vector<GamemodeRecord> readGamemodeList(const void* object) {
    std::vector<GamemodeRecord> records;
    for (const char* node : listNodes(object, 0x08)) records.push_back(readGamemodeRecord(node + 0x10));
    return records;
}

struct LegacyRecord {
    std::string name, path, luaPath, gamemodesPath;
    bool operator==(const LegacyRecord&) const = default;
};

std::vector<LegacyRecord> readLegacyList(const void* object) {
    std::vector<LegacyRecord> records;
    for (const char* node : listNodes(object, 0x08)) records.push_back({stringAt(node, 0x10), stringAt(node, 0x30), stringAt(node, 0x50), stringAt(node, 0x70)});
    return records;
}

void compareGamemodeAndLegacy(const SubsystemContext& context) {
    section("Gamemode and legacy addon objects compared with the stock objects");
    const Api& stockApi = context.stockApi;
    const Api& oursApi = context.oursApi;
    void* const stockGamemode = stockApi.callMain<void*>(slot::GetGamemodeSystem);
    void* const oursGamemode = oursApi.callMain<void*>(slot::GetGamemodeSystem);
    void* const stockLegacy = stockApi.callMain<void*>(slot::GetLegacyAddons);
    void* const oursLegacy = oursApi.callMain<void*>(slot::GetLegacyAddons);

    // Fresh objects: "sandbox" is current, nothing is pending, the lists are empty.
    expectEqual(stringAt(stockGamemode, 0x18), stringAt(oursGamemode, 0x18), "Gamemode: the current gamemode starts the same");
    expectText(stringAt(oursGamemode, 0x18), "sandbox", "Gamemode: the default gamemode is sandbox");
    expect(stringAt(oursGamemode, 0x38).empty() && stringAt(oursGamemode, 0x58).empty(), "Gamemode: nothing is previous or pending at the start");
    expectEqual(listCount(stockGamemode, 0x08), listCount(oursGamemode, 0x08), "Gamemode: the list starts the same");
    expectEqual(listCount(stockLegacy, 0x08), listCount(oursLegacy, 0x08), "LegacyAddons: the list starts the same");

    // The tree: five addons (one with the game's scripts, one with its resources, one with a lua folder, one with a gamemode),
    // a hidden folder and a file that are skipped, and a gamemode that builds on sandbox and asks for console variables.
    const fs::path folder = fs::temp_directory_path() / ("g64gamemode" + std::to_string(GetCurrentProcessId()));
    for (const char* file : {"addons/plainaddon/data.txt", "addons/.hidden/data.txt", "addons/readme.txt", "addons/luaaddon/lua/autorun/g64.lua",
                             "addons/gmaddon/gamemodes/testgm/content/materials/gm.txt", "addons/scriptaddon/scripts/game_sounds_manifest.txt",
                             "addons/scriptaddon/scripts/game_sounds_physics.txt", "addons/scriptaddon/scripts/propdata.txt",
                             "addons/halfscripts/scripts/kb_act.lst", "addons/halfscripts/scripts/kb_def.lst", "addons/resaddon/resource/loadingdialog.res",
                             "addons/resaddon/resource/clientscheme.res", "addons/resaddon/resource/gamemenu.res", "addons/bothaddon/scripts/kb_act.lst",
                             "addons/bothaddon/scripts/kb_def.lst", "addons/bothaddon/scripts/soundmixers.txt", "gamemodes/testgm/content/materials/local.txt"})
        writeFile(folder / file, "x");
    writeFile(folder / "gamemodes" / "testgm" / "testgm.txt",
              "\"testgm\"\n{\n\t\"base\"\t\"sandbox\"\n\t\"title\"\t\"Test GM\"\n\t\"maps\"\t\"^tg_\"\n\t\"category\"\t\"pve\"\n\t\"menusystem\"\t\"1\"\n"
              "\t\"workshopid\"\t\"123456789012\"\n\t\"settings\"\n\t{\n"
              "\t\t\"1\"\t{ \"name\" \"tg_ok_var\" \"text\" \"A\" \"help\" \"h\" \"default\" \"1\" }\n"
              "\t\t\"2\"\t{ \"name\" \"tg_skipped\" \"dontcreate\" \"1\" }\n"
              "\t\t\"3\"\t{ \"name\" \"x\" }\n"
              "\t\t\"4\"\t{ \"name\" \"bad name\" }\n"
              "\t\t\"5\"\t{ \"text\" \"no name\" }\n"
              "\t\t\"6\"\t{ \"name\" \"tg_local_var\" \"default\" \"5\" \"replicate\" \"0\" }\n"
              "\t\t\"7\"\t{ \"name\" \"tg_taken_var\" \"default\" \"9\" }\n"
              "\t\t\"8\"\t{ \"name\" \"tg_taken_command\" }\n\t}\n}\n");
    writeFile(folder / "gamemodes" / "NoInfo" / "other.txt", "x");   // a folder without an info file is no gamemode
    writeFile(folder / "gamemodes" / "UpperCase" / "uppercase.txt", "\"uppercase\"\n{\n\t\"title\"\t\"Upper\"\n}\n");

    const std::string gameFolder = lowerCase(folder.string());
    const InstalledGame stockGame(context.stock, stockApi, gameFolder, kFakeContentFolder);
    const InstalledGame oursGame(context.ours, oursApi, gameFolder, kFakeContentFolder);
    for (const Api* api : {&stockApi, &oursApi}) {
        api->addSearchPath(folder.string(), "MOD", AddType::ToHead);
        api->addSearchPath(folder.string(), "GAME", AddType::ToHead);
    }

    // LegacyAddons slot 0 mounts the folders of <game>\addons and keeps the list.
    onBoth("LegacyAddons Scan", stockLegacy, oursLegacy, [&](void* object) { callSubsystem<void>(object, 0); });
    const std::vector<LegacyRecord> stockAddons = readLegacyList(stockLegacy);
    const std::vector<LegacyRecord> oursAddons = readLegacyList(oursLegacy);
    expect(stockAddons == oursAddons, "LegacyAddons: the list holds the same folders, in the same order");
    expectEqual(listCount(stockLegacy, 0x08), listCount(oursLegacy, 0x08), "LegacyAddons: the count");
    expectEqual(oursAddons.size(), size_t{7}, "LegacyAddons: seven folders are addons (the hidden one and the file are skipped)");
    for (const LegacyRecord& record : oursAddons) {
        const bool lua = record.name == "luaaddon";
        const bool gamemodes = record.name == "gmaddon";
        expect(record.path == "addons/" + record.name && record.luaPath == (lua ? record.path + "/lua" : "") &&
                   record.gamemodesPath == (gamemodes ? record.path + "/gamemodes" : ""),
               "LegacyAddons: the paths of " + record.name);
    }
    for (const char* pathId : {"GAME", "thirdparty"})
        expectText(searchPathsOf(oursApi, pathId), searchPathsOf(stockApi, pathId), std::string("LegacyAddons: the ") + pathId + " search paths");
    // Gamemode slot 2 lists gamemodes/*, and registers the console variables of the settings blocks: the same lookups and registrations.
    for (const Module* module : {&context.stock, &context.ours}) {
        module->observer->console.addForeignVariable("tg_taken_var");
        module->observer->console.addForeignCommand("tg_taken_command");
        module->observer->log.clear();
    }
    onBoth("Gamemode Scan", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 2); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Gamemode: the scan asks the console for the same names and registers the same variables");
    const auto registeredLine = [&](const std::string& name) {
        for (const std::string& line : context.ours.observer->log.lines)
            if (line.find("registered variable \"" + name + "\"") != std::string::npos) return line;
        return std::string();
    };
    expectText(registeredLine("tg_ok_var"), "  registered variable \"tg_ok_var\" default \"1\" flags 0x82180 help \"h\"", "Gamemode: a settings block becomes a replicated variable");
    expectText(registeredLine("tg_local_var"), "  registered variable \"tg_local_var\" default \"5\" flags 0x80180 help \"\"", "Gamemode: replicate 0 leaves the replicate flag out");
    expect(registeredLine("tg_taken_var").empty() && registeredLine("tg_taken_command").empty() && registeredLine("tg_skipped").empty() && registeredLine("x").empty() &&
               registeredLine("bad name").empty(),
           "Gamemode: names that exist, are refused or are marked dontcreate are not registered");
    const std::vector<GamemodeRecord> stockList = readGamemodeList(stockGamemode);
    const std::vector<GamemodeRecord> oursList = readGamemodeList(oursGamemode);
    expect(stockList == oursList, "Gamemode: the list holds the same records, in the same order");
    expectEqual(listCount(stockGamemode, 0x08), listCount(oursGamemode, 0x08), "Gamemode: the count");
    const auto recordOf = [&](const char* name) -> const GamemodeRecord* {
        for (const GamemodeRecord& record : oursList)
            if (record.name == name) return &record;
        return nullptr;
    };
    const GamemodeRecord* const test = recordOf("testgm");
    expect(test && test->exists && test->menuSystem && test->title == "Test GM" && test->base == "sandbox" && test->maps == "^tg_" && test->category == "pve" &&
               test->workshopId == 123456789012ull,
           "Gamemode: the generated gamemode is read");
    expect(recordOf("uppercase") && recordOf("uppercase")->title == "Upper" && !recordOf("UpperCase") && !recordOf("noinfo"),
           "Gamemode: folder names are lower-cased and a folder without an info file is skipped");
    expect(recordOf("sandbox") && recordOf("base"), "Gamemode: the game's own gamemodes are listed");

    // Find and GetCurrentInfo.
    for (const char* name : {"testgm", "sandbox", "base", "uppercase", "nonexistent", ""}) {
        const std::string wanted = name;
        const GamemodeRecord fromStock = readGamemodeRecord(callSubsystem<const char*>(stockGamemode, 5, &wanted));
        const GamemodeRecord fromOurs = readGamemodeRecord(callSubsystem<const char*>(oursGamemode, 5, &wanted));
        expect(fromStock == fromOurs, std::string("Gamemode: Find(\"") + name + "\")");
    }
    expect(readGamemodeRecord(callSubsystem<const char*>(stockGamemode, 4)) == readGamemodeRecord(callSubsystem<const char*>(oursGamemode, 4)), "Gamemode: GetCurrentInfo");
    expect(callSubsystem<const void*>(oursGamemode, 7) == static_cast<const char*>(oursGamemode) + 8 && callSubsystem<const void*>(oursLegacy, 1) == static_cast<const char*>(oursLegacy) + 8,
           "the list slots return the container inside the object");
    for (const char* pathId : {"GAME", "thirdparty"})
        expectText(searchPathsOf(oursApi, pathId), searchPathsOf(stockApi, pathId), std::string("Gamemode: the ") + pathId + " search paths after the scan");

    // SetGamemode switches to another gamemode (content folders of the gamemode and its bases are mounted) and counts a generation.
    const int stockGeneration = stockApi.callMain<int>(slot::GenerationCounterGet);
    const int oursGeneration = oursApi.callMain<int>(slot::GenerationCounterGet);
    const std::string testName = "testgm";
    onBoth("Gamemode SetGamemode", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 0, &testName); });
    const auto sameFields = [&](const std::string& what) {
        for (const size_t offset : {size_t{0x18}, size_t{0x38}, size_t{0x58}})
            expectEqual(stringAt(stockGamemode, offset), stringAt(oursGamemode, offset), "Gamemode: the string at +" + std::to_string(offset) + " " + what);
        expect(readGamemodeList(stockGamemode) == readGamemodeList(oursGamemode), "Gamemode: the list " + what);
        for (const char* pathId : {"GAME", "thirdparty"})
            expectText(searchPathsOf(oursApi, pathId), searchPathsOf(stockApi, pathId), std::string("Gamemode: the ") + pathId + " search paths " + what);
    };
    sameFields("after SetGamemode");
    expectText(stringAt(oursGamemode, 0x18), "testgm", "Gamemode: SetGamemode makes the gamemode current");
    expectText(stringAt(oursGamemode, 0x38), "sandbox", "Gamemode: SetGamemode remembers the gamemode it left");
    expectText(stringAt(oursGamemode, 0x58), "testgm", "Gamemode: SetGamemode records the request");
    expectEqual(stockApi.callMain<int>(slot::GenerationCounterGet) - stockGeneration, oursApi.callMain<int>(slot::GenerationCounterGet) - oursGeneration,
                "Gamemode: SetGamemode counts a generation like the stock object");
    expect(oursApi.callMain<int>(slot::GenerationCounterGet) > oursGeneration, "Gamemode: the generation counter moved");
    expect(searchPathsOf(oursApi, "GAME").find("content") != std::string::npos, "Gamemode: the content folders are mounted");

    // The same gamemode again, an unknown one and a second switch (the first previous gamemode is kept).
    const std::string unknown = "doesnotexist";
    const std::string second = "uppercase";
    for (const std::string* name : {&testName, &unknown, &second}) {
        onBoth("Gamemode SetGamemode", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 0, name); });
        sameFields("after SetGamemode(" + *name + ")");
    }
    onBoth("Gamemode scan if pending", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 9); });
    sameFields("after slot 9");

    // RestorePrevious goes back and forgets.
    const int stockBeforeRestore = stockApi.callMain<int>(slot::GenerationCounterGet);
    const int oursBeforeRestore = oursApi.callMain<int>(slot::GenerationCounterGet);
    onBoth("Gamemode RestorePrevious", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 1); });
    sameFields("after RestorePrevious");
    expectText(stringAt(oursGamemode, 0x18), "sandbox", "Gamemode: RestorePrevious returns to the gamemode that was left");
    expect(stringAt(oursGamemode, 0x38).empty() && stringAt(oursGamemode, 0x58).empty(), "Gamemode: RestorePrevious clears the request and the previous gamemode");
    expectEqual(stockApi.callMain<int>(slot::GenerationCounterGet) - stockBeforeRestore, oursApi.callMain<int>(slot::GenerationCounterGet) - oursBeforeRestore,
                "Gamemode: RestorePrevious counts a generation like the stock object");
    onBoth("Gamemode RestorePrevious again", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 1); });
    sameFields("after a second RestorePrevious");

    // SetCurrentName only stores the name; Clear drops the list and the content folders.
    const std::string base = "base";
    onBoth("Gamemode SetCurrentName", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 6, &base); });
    expect(readGamemodeRecord(callSubsystem<const char*>(stockGamemode, 4)) == readGamemodeRecord(callSubsystem<const char*>(oursGamemode, 4)), "Gamemode: GetCurrentInfo follows SetCurrentName");
    const std::string sandbox = "sandbox";
    onBoth("Gamemode SetCurrentName", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 6, &sandbox); });
    onBoth("Gamemode Clear", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 3); });
    sameFields("after Clear");
    expectEqual(listCount(oursGamemode, 0x08), size_t{0}, "Gamemode: Clear empties the list");

    // Leave both DLLs as they were found.
    for (const Api* api : {&stockApi, &oursApi}) {
        for (const int storeId : {8, 0x12, 0xa}) api->callMain<void>(slot::RemoveSearchPathsByStoreId, storeId);
        api->callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "MOD");
        api->callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "GAME");
    }
    closeCachedFolders();
    std::error_code ignored;
    fs::remove_all(folder, ignored);
}
