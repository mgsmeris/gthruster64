// Included into fstest.cpp's anonymous namespace by the subsystem tests that call the stock and our objects through their vtables.
#pragma once

// A call of slot `slot` of a subsystem object (the object's first member is the pointer to its vtable).
template <class R, class... A>
R callSubsystem(void* object, int slot, A... args) {
    return reinterpret_cast<R (*)(void*, A...)>((*static_cast<void***>(object))[slot])(object, args...);
}

// Runs `function` and tells whether it came back without a hardware exception. The stock DLL runs here without the engine around
// it, so a call that needs a service the test does not provide shows as a failed check instead of ending the test run.
template <class F>
bool runGuarded(F&& function) {
    return callGuarded([](void* argument) { (*static_cast<F*>(argument))(); }, &function) == 0;
}

// The same call on the stock object (guarded) and on ours; the check names the call when the stock one faulted.
template <class F>
void onBoth(const char* what, void* stockObject, void* oursObject, F&& call) {
    expect(runGuarded([&] { call(stockObject); }), std::string("the stock object runs ") + what);
    call(oursObject);
}

// The object fields the subsystem tests compare, read the way the game's modules read them.
inline const std::string& stringAt(const void* object, size_t offset) { return *reinterpret_cast<const std::string*>(static_cast<const char*>(object) + offset); }

// The elements of an MSVC std::list container at `offset` of the object, as the addresses of the nodes.
inline std::vector<const char*> listNodes(const void* object, size_t offset) {
    const char* const base = static_cast<const char*>(object) + offset;
    const char* const* const head = *reinterpret_cast<const char* const* const*>(base);
    std::vector<const char*> nodes;
    for (const char* const* at = reinterpret_cast<const char* const*>(head[0]); at != head; at = reinterpret_cast<const char* const*>(at[0]))
        nodes.push_back(reinterpret_cast<const char*>(at));
    return nodes;
}

inline size_t listCount(const void* object, size_t offset) { return reinterpret_cast<const size_t*>(static_cast<const char*>(object) + offset)[1]; }

// The text GetSearchPath returns for a path ID: the paths joined with ';'.
inline std::string searchPathsOf(const Api& api, const char* pathId) {
    char buffer[16384] = {};
    api.callMain<int>(slot::GetSearchPath, pathId, false, buffer, static_cast<int>(sizeof buffer));
    return buffer;
}

// ---------------------------------------------------------------------------------------------
// What the DLL objects take from the engine: each loaded DLL is connected to a recording console (fstest_fakes.inc), and a game
// interface can be handed over through slot 113 of the file system.

constexpr const char* kFakeContentFolder = "C:\\g64fake\\content";

// Hands a recording game interface to the DLL for the lifetime of the object.
class InstalledGame {
public:
    InstalledGame(const Module& module, const Api& api, const std::string& gameFolder, const std::string& contentFolder) : module_(module), api_(api) {
        module_.observer->game = std::make_unique<RecordingGame>(module_.observer->log, gameFolder, contentFolder);
        api_.callMain<void>(slot::SetGlobal113, module_.observer->game->pointer());
    }
    ~InstalledGame() {
        api_.callMain<void>(slot::SetGlobal113, static_cast<void*>(nullptr));
        module_.observer->game.reset();
    }
    InstalledGame(const InstalledGame&) = delete;
    InstalledGame& operator=(const InstalledGame&) = delete;

private:
    const Module& module_;
    const Api& api_;
};

// SetValue(const char*) on a console variable object: slot 2 of its IConVar part at +0x30.
inline void setVariable(void* variable, const char* text) {
    void* const iconvar = static_cast<char*>(variable) + 0x30;
    reinterpret_cast<void (*)(void*, const char*)>((*static_cast<void***>(iconvar))[2])(iconvar, text);
}

// The text the variable holds now (the string pointer at +0x48).
inline std::string variableText(const void* variable) { return textAt(*reinterpret_cast<const char* const*>(static_cast<const char*>(variable) + 0x48)); }

// The two DLLs made the same calls in the same order; on a difference the first lines that differ are printed.
inline void expectSameCalls(const CallLog& stock, const CallLog& ours, const std::string& what) {
    const size_t common = std::min(stock.lines.size(), ours.lines.size());
    size_t first = 0;
    while (first < common && stock.lines[first] == ours.lines[first]) ++first;
    const bool same = first == common && stock.lines.size() == ours.lines.size();
    if (!same) {
        printf("    calls differ at line %zu of %zu (stock) / %zu (ours)\n", first, stock.lines.size(), ours.lines.size());
        for (size_t line = first; line < first + 3; ++line) {
            if (line < stock.lines.size()) printf("      stock: %s\n", stock.lines[line].c_str());
            if (line < ours.lines.size()) printf("      ours : %s\n", ours.lines[line].c_str());
        }
    }
    expect(same, what);
}
