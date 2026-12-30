// What the DLLs ask of the engine's console and the game interface, compared between the stock DLL and ours: the objects registered
// at Init, the language variables and the LanguageChanged call into the script interface, the "gamemode" variable and Gamemode
// slot 8. Both DLLs are connected to recording fakes (fstest_fakes.inc); the logs must be equal.
#include "fstest_subsystem_calls.inc"

// The variables and commands the stock DLL registers at Init that this DLL leaves out: the queued loader is not part of it.
constexpr const char* kStockOnlyRegistration = "  registered command \"loader_dump_table\"";

void compareConsoleRegistration(const SubsystemContext& context) {
    CallLog stock, ours;
    for (const std::string& line : context.stock.observer->loadLog) {
        if (line.rfind(kStockOnlyRegistration, 0) != 0) stock.add(line);
        else stock.lines.pop_back();   // the Register call that announced it
    }
    ours.lines = context.ours.observer->loadLog;
    expectSameCalls(stock, ours, "Console: Connect and Init register the same variables and commands in the same order");
    if (stock.lines != ours.lines) {
        for (const std::string& line : context.stock.observer->loadLog) printf("      stock| %s\n", line.c_str());
        for (const std::string& line : ours.lines) printf("      ours | %s\n", line.c_str());
    }

    size_t variables = 0, commands = 0;
    for (const std::string& line : ours.lines) {
        variables += line.rfind("  registered variable", 0) == 0;
        commands += line.rfind("  registered command", 0) == 0;
    }
    printf("  %zu variables and %zu commands registered at Init\n", variables, commands);
    expectEqual(variables, size_t{18}, "Console: 18 variables are registered at Init");
    expectEqual(commands, size_t{2}, "Console: the two async commands are registered at Init");
    expect(context.ours.observer->console.registered("gmod_language") && context.ours.observer->console.registered("gamemode"), "Console: gmod_language and gamemode are registered");
}

void compareLanguageConsole(const SubsystemContext& context) {
    const Api& stockApi = context.stockApi;
    const Api& oursApi = context.oursApi;
    void* const stockLanguage = stockApi.callMain<void*>(slot::GetLanguage);
    void* const oursLanguage = oursApi.callMain<void*>(slot::GetLanguage);
    const std::string folder = fs::temp_directory_path().string();
    const InstalledGame stockGame(context.stock, stockApi, folder, kFakeContentFolder);
    const InstalledGame oursGame(context.ours, oursApi, folder, kFakeContentFolder);
    for (const Module* module : {&context.stock, &context.ours}) module->observer->console.addForeignVariable("cl_language");
    const auto resetLogs = [&] {
        context.stock.observer->log.clear();
        context.ours.observer->log.clear();
    };
    const auto bothLanguage = [&](const char* what, auto&& call) {
        resetLogs();
        onBoth(what, stockLanguage, oursLanguage, call);
    };
    void* const stockVariable = context.stock.observer->console.registered("gmod_language");
    void* const oursVariable = context.ours.observer->console.registered("gmod_language");
    expect(stockVariable && oursVariable, "Console: both DLLs registered gmod_language");
    if (!stockVariable || !oursVariable) return;

    // A change of language runs the LanguageChanged hook in the menu and the client script state, a forced one does not.
    bothLanguage("SetLanguage english", [&](void* object) { callSubsystem<void>(object, 0, static_cast<const char*>("en"), true); });
    bothLanguage("SetLanguage german", [&](void* object) { callSubsystem<void>(object, 0, static_cast<const char*>("de"), false); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: SetLanguage runs the LanguageChanged call the same way");
    expectText(stringAt(oursLanguage, 0x18), "de", "Console: the language code is stored");
    expectText(variableText(oursVariable), variableText(stockVariable), "Console: gmod_language holds the same text after SetLanguage");
    const size_t hookCalls = std::count_if(context.ours.observer->log.lines.begin(), context.ours.observer->log.lines.end(),
                                           [](const std::string& line) { return line.find("\"LanguageChanged\"") != std::string::npos; });
    expectEqual(hookCalls, size_t{2}, "Console: the hook is called once in each of the two script states");
    if (hookCalls != 2)
        for (const std::string& line : context.ours.observer->log.lines) printf("      ours | %s\n", line.c_str());

    context.stock.observer->game->setHandlerValid(false);
    context.ours.observer->game->setHandlerValid(false);
    bothLanguage("SetLanguage french", [&](void* object) { callSubsystem<void>(object, 0, static_cast<const char*>("fr"), false); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: an invalid handler is only released");
    context.stock.observer->game->setHandlerValid(true);
    context.ours.observer->game->setHandlerValid(true);

    bothLanguage("SetLanguage forced", [&](void* object) { callSubsystem<void>(object, 0, static_cast<const char*>("de"), true); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: a forced SetLanguage does not run the hook");
    expectEqual(context.ours.observer->log.lines.size(), size_t{0}, "Console: a forced SetLanguage asks the engine nothing");
    bothLanguage("SetLanguage unchanged", [&](void* object) { callSubsystem<void>(object, 0, static_cast<const char*>("de"), false); });
    expectEqual(context.ours.observer->log.lines.size(), size_t{0}, "Console: an unchanged code asks the engine nothing");
    bothLanguage("SetLanguage without files", [&](void* object) { callSubsystem<void>(object, 0, static_cast<const char*>("xx"), false); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: a code without phrase files runs no hook");

    // Slot 4 puts the Source name of the code into cl_language.
    for (const char* code : {"de", "en", "pt-PT", "zh-CN", "el", "xx"}) {
        bothLanguage("SetLanguage", [&](void* object) { callSubsystem<void>(object, 0, code, true); });
        resetLogs();
        bothLanguage("SetEngineLanguage", [&](void* object) { callSubsystem<void>(object, 4); });
        expectSameCalls(context.stock.observer->log, context.ours.observer->log, std::string("Console: cl_language for the code ") + code);
        expect(!context.ours.observer->log.lines.empty() && context.ours.observer->log.lines.back().rfind("cl_language[2](", 0) == 0, "Console: slot 4 sets cl_language");
    }

    // A change of the gmod_language variable selects that language; a short value reapplies the current one.
    bothLanguage("gmod_language", [&](void* object) { setVariable(object == stockLanguage ? stockVariable : oursVariable, "fr"); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: setting gmod_language selects the language");
    expectText(stringAt(oursLanguage, 0x18), "fr", "Console: gmod_language selects fr");
    expectText(stringAt(stockLanguage, 0x18), "fr", "Console: ... and so does the stock variable");
    bothLanguage("gmod_language empty", [&](void* object) { setVariable(object == stockLanguage ? stockVariable : oursVariable, ""); });
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: an empty gmod_language reapplies the current language");
    expectText(variableText(oursVariable), variableText(stockVariable), "Console: gmod_language is filled with the current code again");
    expect(stringAt(stockLanguage, 0x18) == stringAt(oursLanguage, 0x18), "Console: the language code after the empty value");
}

void compareGamemodeConsole(const SubsystemContext& context) {
    const Api& stockApi = context.stockApi;
    const Api& oursApi = context.oursApi;
    void* const stockGamemode = stockApi.callMain<void*>(slot::GetGamemodeSystem);
    void* const oursGamemode = oursApi.callMain<void*>(slot::GetGamemodeSystem);
    const fs::path folder = fs::temp_directory_path() / ("g64console" + std::to_string(GetCurrentProcessId()));
    writeFile(folder / "gamemodes" / "consolegm" / "consolegm.txt", "\"consolegm\"\n{\n\t\"title\"\t\"Console GM\"\n\t\"base\"\t\"base\"\n}\n");
    const InstalledGame stockGame(context.stock, stockApi, folder.string(), kFakeContentFolder);
    const InstalledGame oursGame(context.ours, oursApi, folder.string(), kFakeContentFolder);
    for (const Api* api : {&stockApi, &oursApi}) api->addSearchPath(folder.string(), "GAME", AddType::ToHead);
    onBoth("Gamemode Scan", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 2); });

    void* const stockVariable = context.stock.observer->console.registered("gamemode");
    void* const oursVariable = context.ours.observer->console.registered("gamemode");
    expect(stockVariable && oursVariable, "Console: both DLLs registered the gamemode variable");
    if (!stockVariable || !oursVariable) return;
    expectText(variableText(oursVariable), "sandbox", "Console: the gamemode variable starts as sandbox");
    expectText(variableText(stockVariable), "sandbox", "Console: ... in the stock DLL too");

    const auto setBoth = [&](const char* value) {
        setVariable(stockVariable, value);
        setVariable(oursVariable, value);
    };
    const int stockGeneration = stockApi.callMain<int>(slot::GenerationCounterGet);
    const int oursGeneration = oursApi.callMain<int>(slot::GenerationCounterGet);
    context.stock.observer->log.clear();
    context.ours.observer->log.clear();
    setBoth("consolegm");
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: a change of the gamemode variable asks the engine the same things");
    expectText(variableText(oursVariable), variableText(stockVariable), "Console: the gamemode variable after a valid change");
    expectText(stringAt(oursGamemode, 0x18), "consolegm", "Console: the gamemode variable switches the gamemode");
    expectText(stringAt(stockGamemode, 0x18), "consolegm", "Console: ... in the stock object too");
    expectEqual(stockApi.callMain<int>(slot::GenerationCounterGet) - stockGeneration, oursApi.callMain<int>(slot::GenerationCounterGet) - oursGeneration,
                "Console: the switch counts a generation like the stock one");
    expect(oursApi.callMain<int>(slot::GenerationCounterGet) > oursGeneration, "Console: the generation counter moved");
    expect(readGamemodeList(stockGamemode) == readGamemodeList(oursGamemode), "Console: the gamemode lists after the switch");
    for (const char* pathId : {"GAME", "thirdparty"})
        expectText(searchPathsOf(oursApi, pathId), searchPathsOf(stockApi, pathId), std::string("Console: the ") + pathId + " search paths after the switch");

    setBoth("nosuchgamemode");
    expectText(variableText(oursVariable), "consolegm", "Console: an unknown gamemode puts the old value back");
    expectText(variableText(stockVariable), "consolegm", "Console: ... in the stock DLL too");
    setBoth("consolegm");
    expectText(stringAt(oursGamemode, 0x18), "consolegm", "Console: the current gamemode is unchanged");

    // Slot 8 forwards three arguments to the script host and returns its answer.
    context.stock.observer->log.clear();
    context.ours.observer->log.clear();
    const int64_t stockAnswer = callSubsystem<int64_t>(stockGamemode, 8, uint64_t{1}, uint64_t{0x22}, uint64_t{0x333});
    const int64_t oursAnswer = callSubsystem<int64_t>(oursGamemode, 8, uint64_t{1}, uint64_t{0x22}, uint64_t{0x333});
    expectEqual(oursAnswer, stockAnswer, "Console: Gamemode slot 8 returns what the script host returned");
    expectSameCalls(context.stock.observer->log, context.ours.observer->log, "Console: Gamemode slot 8 calls the script host the same way");
    expectEqual(context.ours.observer->log.lines.size(), size_t{2}, "Console: slot 8 asks the game for the script host and calls it");

    const std::string sandbox = "sandbox";
    onBoth("Gamemode SetCurrentName", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 6, &sandbox); });
    onBoth("Gamemode Clear", stockGamemode, oursGamemode, [&](void* object) { callSubsystem<void>(object, 3); });
    for (const Api* api : {&stockApi, &oursApi}) {
        api->callMain<void>(slot::RemoveSearchPathsByStoreId, 0xa);
        api->callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "GAME");
    }
    closeCachedFolders();
    std::error_code ignored;
    fs::remove_all(folder, ignored);
}

// The folder of the engine's content packs comes from the game interface (the stock DLL asks it in the same place, RVA 6937; its own
// GameDepot slot 0 needs Steam and cannot run here): GameDepot slot 0 mounts the packs of the games that are not installed from there.
void checkDepotBaseDirectory(const SubsystemContext& context) {
    void* const oursDepot = context.oursApi.callMain<void*>(slot::GetGameDepotSystem);
    const fs::path content = fs::temp_directory_path() / ("g64content" + std::to_string(GetCurrentProcessId()));
    for (const char* game : {"hl2", "cstrike", "tf"}) {
        const std::string prefix = (content / "sourceengine" / (std::string("content_") + game)).string();
        writePack(prefix, {{"scripts/g64.txt", "x", 0, kInDirectoryFile}});
        fs::copy_file(prefix + "_dir.vpk", prefix + ".vpk", fs::copy_options::overwrite_existing);
    }
    const InstalledGame oursGame(context.ours, context.oursApi, fs::temp_directory_path().string(), content.string());
    const std::string before = searchPathsOf(context.oursApi, "GAME");
    callSubsystem<void>(oursDepot, 0);
    const std::string after = searchPathsOf(context.oursApi, "GAME");
    expect(after.find((content / "sourceengine" / "content_hl2.vpk").string()) != std::string::npos && before.find(content.string()) == std::string::npos,
           "Console: the engine content packs are mounted from the folder the game interface gave");
    context.oursApi.callMain<void>(slot::RemoveSearchPathsByStoreId, 7);
    context.oursApi.callMain<void>(slot::RemoveSearchPathsByStoreId, 10);
    closeCachedFolders();
    std::error_code ignored;
    fs::remove_all(content, ignored);
}

void compareConsole(const SubsystemContext& context) {
    section("Console, script and game interfaces compared with the stock DLL");
    compareConsoleRegistration(context);
    compareLanguageConsole(context);
    compareGamemodeConsole(context);
    checkDepotBaseDirectory(context);
}
