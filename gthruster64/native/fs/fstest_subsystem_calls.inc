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
// What the stock objects take from the engine and the test has to provide.

// A console system and a game interface whose every method returns a pointer to one dummy object: FindVar and FindCommand find
// something, so a gamemode's console variables count as registered and nothing is created, and a console variable reference
// resolves to the dummy, which swallows SetValue.
inline void* fakeEngineMethod(void*);
struct FakeEngineObject {
    void** vtable;
};
inline FakeEngineObject g_fakeEngineObject;
inline void* fakeEngineMethod(void*) { return &g_fakeEngineObject; }

constexpr size_t kStockConsolePointer = 0xE4D50;       // the stock DLL's exported pointer to the console system (RVA of the global in .data)
constexpr size_t kStockConsoleInternalPointer = 0xE4D58;   // the copy its own code reads

class FakeConsole {
public:
    explicit FakeConsole(const Module& stock)
        : slot_(reinterpret_cast<void**>(reinterpret_cast<char*>(stock.handle) + kStockConsolePointer)), internalSlot_(slot_ + (kStockConsoleInternalPointer - kStockConsolePointer) / sizeof(void*)),
          saved_(*slot_), savedInternal_(*internalSlot_) {
        for (void*& method : methods_) method = reinterpret_cast<void*>(&fakeEngineMethod);
        g_fakeEngineObject.vtable = methods_;
        *slot_ = &g_fakeEngineObject;
        *internalSlot_ = &g_fakeEngineObject;
    }
    ~FakeConsole() {
        *slot_ = saved_;
        *internalSlot_ = savedInternal_;
    }
    FakeConsole(const FakeConsole&) = delete;
    FakeConsole& operator=(const FakeConsole&) = delete;

private:
    void** slot_;
    void** internalSlot_;
    void* saved_;
    void* savedInternal_;
    void* methods_[64];
};

// The game interface the stock objects ask for the game folder (slot 113 of the file system hands it over). Method 1 returns the
// folder; the other methods are the game's script interface and are never reached by the calls the tests make.
class FakeGame {
public:
    FakeGame(const Api& stockApi, std::string folder) : api_(stockApi), folder_(std::move(folder)) {
        for (void*& method : methods_) method = nullptr;
        methods_[1] = reinterpret_cast<void*>(&folderOf);
        object_.vtable = methods_;
        g_folder = &folder_;
        api_.callMain<void>(slot::SetGlobal113, static_cast<void*>(&object_));
    }
    ~FakeGame() { api_.callMain<void>(slot::SetGlobal113, static_cast<void*>(nullptr)); }
    FakeGame(const FakeGame&) = delete;
    FakeGame& operator=(const FakeGame&) = delete;

private:
    static inline const std::string* g_folder = nullptr;
    static const char* folderOf(void*) { return g_folder->c_str(); }

    const Api& api_;
    std::string folder_;
    FakeEngineObject object_;
    void* methods_[16];
};
