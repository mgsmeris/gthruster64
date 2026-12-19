// Included into fstest.cpp's anonymous namespace before `Module`. Fake engine objects (the console, the game interface and the script
// interface behind it) that record every call they get in a log, so that the stock DLL and ours can be compared by what they ask of
// the engine: the same calls with the same arguments in the same order. Pointers never appear in a log; the arguments are written as
// numbers, text or the names of the fake objects.

struct CallLog {
    std::vector<std::string> lines;
    void add(std::string line) { lines.push_back(std::move(line)); }
    void clear() { lines.clear(); }
};

inline std::map<const void*, std::string>& fakeObjectNames() {
    static std::map<const void*, std::string> names;
    return names;
}

// The text at `pointer`, or "<unreadable>": the arguments come from code under test.
inline bool copyTextGuarded(const char* pointer, char* out, size_t capacity) {
    __try {
        size_t length = 0;
        for (; length + 1 < capacity && pointer[length]; ++length) out[length] = pointer[length];
        out[length] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline std::string textAt(const void* pointer) {
    if (!pointer) return "<null>";
    char text[256];
    return copyTextGuarded(static_cast<const char*>(pointer), text, sizeof text) ? std::string(text) : std::string("<unreadable>");
}

inline std::string hexOf(uint64_t value) {
    char text[32];
    snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

// An object whose vtable has a recording function in every slot. `kinds` tells how many arguments a slot takes and how to write them:
// i = 32-bit number, b = byte, q = 64-bit number, s = text, o = a fake object (by name) or null.
class FakeObject {
public:
    using Answer = std::function<uint64_t(const uint64_t* arguments)>;
    static constexpr int kSlots = 96;

    FakeObject(std::string name, CallLog& log) : name_(std::move(name)), log_(&log) {
        fillTable(std::make_integer_sequence<int, kSlots>());
        vtable_ = table_;
        fakeObjectNames()[this] = name_;
    }
    ~FakeObject() { fakeObjectNames().erase(this); }
    FakeObject(const FakeObject&) = delete;
    FakeObject& operator=(const FakeObject&) = delete;

    void* pointer() { return this; }
    FakeObject& slot(int index, const char* kinds, uint64_t result = 0) {
        specs_[static_cast<size_t>(index)].kinds = kinds;
        specs_[static_cast<size_t>(index)].result = result;
        return *this;
    }
    FakeObject& answer(int index, const char* kinds, Answer answer) {
        specs_[static_cast<size_t>(index)].kinds = kinds;
        specs_[static_cast<size_t>(index)].answer = std::move(answer);
        return *this;
    }
    void setResult(int index, uint64_t result) { specs_[static_cast<size_t>(index)].result = result; }

private:
    struct Spec {
        std::string kinds;
        uint64_t result = 0;
        Answer answer;
    };

    template <int... Slots>
    void fillTable(std::integer_sequence<int, Slots...>) {
        ((table_[Slots] = reinterpret_cast<void*>(&thunk<Slots>)), ...);
    }

    template <int Slot>
    static uint64_t thunk(FakeObject* self, uint64_t first, uint64_t second, uint64_t third) {
        const uint64_t arguments[3] = {first, second, third};
        return self->call(Slot, arguments);
    }

    uint64_t call(int slot, const uint64_t* arguments) {
        Spec& spec = specs_[static_cast<size_t>(slot)];
        std::string line = name_ + "[" + std::to_string(slot) + "](";
        for (size_t at = 0; at < spec.kinds.size(); ++at) {
            if (at) line += ", ";
            const uint64_t value = arguments[at];
            switch (spec.kinds[at]) {
            case 'i': line += std::to_string(static_cast<int32_t>(value)); break;
            case 'b': line += std::to_string(static_cast<uint8_t>(value)); break;
            case 'q': line += hexOf(value); break;
            case 's': line += "\"" + textAt(reinterpret_cast<const void*>(value)) + "\""; break;
            case 'o': {
                const auto found = fakeObjectNames().find(reinterpret_cast<const void*>(value));
                line += value == 0 ? "null" : found != fakeObjectNames().end() ? found->second : "<object>";
                break;
            }
            default: line += "?"; break;
            }
        }
        log_->add(line + ")");
        return spec.answer ? spec.answer(arguments) : spec.result;
    }

    void** vtable_ = nullptr;   // must stay the first member: the code under test reads it as the object's vtable pointer
    void* table_[kSlots] = {};
    std::string name_;
    CallLog* log_;
    Spec specs_[kSlots];
};

// A console variable that the DLL under test did not create: found by name, and a SetValue(text) on it is recorded.
struct ForeignVariable {
    ForeignVariable(const std::string& name, CallLog& log) : base(name + ".ConVar", log), setter(name, log) {
        setter.slot(2, "s");
        base.slot(1, "", 0);
        vtable = *reinterpret_cast<void***>(&base);
    }
    void** vtable;                  // +0x00: the ConCommandBase part; IsCommand answers false
    char reserved[0x28];            // +0x08..+0x30
    FakeObject setter;              // +0x30: the IConVar part (SetValue(int)=0, SetValue(float)=1, SetValue(const char*)=2)
    FakeObject base;
};

// The engine's console as the DLLs see it: it keeps the objects that are registered with it, answers FindVar and FindCommand from them
// (and from the names added as foreign), and writes what it is asked into the log.
class RecordingConsole {
public:
    static constexpr int kAllocateDllIdentifier = 5, kRegister = 6, kFindVarNonConst = 12, kFindVar = 13, kFindCommandNonConst = 14, kFindCommand = 15,
                         kProcessQueued = 33;

    explicit RecordingConsole(CallLog& log) : log_(&log), object_("ICvar", log) {
        object_.slot(kAllocateDllIdentifier, "", 7);
        object_.answer(kRegister, "", [this](const uint64_t* arguments) { return registerObject(reinterpret_cast<char*>(arguments[0])); });
        for (const int slot : {kFindVarNonConst, kFindVar}) object_.answer(slot, "s", [this](const uint64_t* arguments) { return find(arguments[0], false); });
        for (const int slot : {kFindCommandNonConst, kFindCommand}) object_.answer(slot, "s", [this](const uint64_t* arguments) { return find(arguments[0], true); });
        object_.slot(kProcessQueued, "");
    }

    void* pointer() { return object_.pointer(); }

    // A variable or command the DLLs are to find although they did not create it.
    void addForeignVariable(const std::string& name) { foreign_.emplace(name, std::make_unique<ForeignVariable>(name, *log_)); }
    void addForeignCommand(const std::string& name) { foreignCommands_.insert(name); }

    // The object a DLL registered under `name`, null when there is none.
    char* registered(const std::string& name) const {
        const auto found = registered_.find(name);
        return found == registered_.end() ? nullptr : found->second.object;
    }

private:
    struct Entry {
        char* object;
        bool command;
    };

    // The DLL's own ConCommandBase starts with the vtable; name at +0x18, help at +0x20, flags at +0x28, a variable's default value at +0x40.
    uint64_t registerObject(char* object) {
        const bool command = reinterpret_cast<bool (*)(void*)>((*reinterpret_cast<void***>(object))[1])(object);
        const std::string name = textAt(*reinterpret_cast<const char* const*>(object + 0x18));
        const std::string help = textAt(*reinterpret_cast<const char* const*>(object + 0x20));
        const int flags = *reinterpret_cast<const int*>(object + 0x28);
        if (command) log_->add("  registered command \"" + name + "\" flags " + hexOf(static_cast<uint32_t>(flags)) + " help \"" + help + "\"");
        else
            log_->add("  registered variable \"" + name + "\" default \"" + textAt(*reinterpret_cast<const char* const*>(object + 0x40)) + "\" flags " +
                      hexOf(static_cast<uint32_t>(flags)) + " help \"" + help + "\"");
        registered_[name] = {object, command};
        *reinterpret_cast<bool*>(object + 0x10) = true;
        return 0;
    }

    uint64_t find(uint64_t nameArgument, bool wantCommand) {
        const std::string name = textAt(reinterpret_cast<const void*>(nameArgument));
        const auto own = registered_.find(name);
        if (own != registered_.end() && own->second.command == wantCommand) return reinterpret_cast<uint64_t>(own->second.object);
        if (wantCommand) return foreignCommands_.count(name) ? reinterpret_cast<uint64_t>(&dummyCommand_) : 0;
        const auto other = foreign_.find(name);
        return other == foreign_.end() ? 0 : reinterpret_cast<uint64_t>(other->second.get());
    }

    CallLog* log_;
    FakeObject object_;
    std::map<std::string, Entry> registered_;
    std::map<std::string, std::unique_ptr<ForeignVariable>> foreign_;
    std::set<std::string> foreignCommands_;
    char dummyCommand_[0x48] = {};
};

// The game interface and the script system behind it, as far as the file system calls them. The game answers with the folders given;
// two script states exist (0 and 2); the handler object reports `handlerValid`.
class RecordingGame {
public:
    static constexpr int kGameDirectory = 1, kLuaShared = 5, kScriptHost = 7, kContentDirectory = 30;

    RecordingGame(CallLog& log, std::string gameFolder, std::string contentFolder)
        : gameFolder_(std::move(gameFolder)), contentFolder_(std::move(contentFolder)), game_("Game", log), shared_("LuaShared", log), menu_("ScriptState2", log),
          client_("ScriptState0", log), hookTable_("HookTable", log), handler_("Handler", log), host_("ScriptHost", log) {
        game_.slot(kGameDirectory, "", reinterpret_cast<uint64_t>(gameFolder_.c_str()));
        game_.slot(kLuaShared, "", reinterpret_cast<uint64_t>(shared_.pointer()));
        game_.slot(kScriptHost, "", reinterpret_cast<uint64_t>(host_.pointer()));
        game_.slot(kContentDirectory, "", reinterpret_cast<uint64_t>(contentFolder_.c_str()));
        shared_.answer(6, "b", [this](const uint64_t* arguments) {
            const uint8_t state = static_cast<uint8_t>(arguments[0]);
            return state == 2 ? reinterpret_cast<uint64_t>(menu_.pointer()) : state == 0 ? reinterpret_cast<uint64_t>(client_.pointer()) : uint64_t{0};
        });
        for (FakeObject* script : {&menu_, &client_}) {
            script->slot(79, "", reinterpret_cast<uint64_t>(handler_.pointer()));
            script->slot(58, "", reinterpret_cast<uint64_t>(hookTable_.pointer()));
            script->slot(29, "si");
            script->slot(65, "i");
            script->slot(78, "o");
        }
        hookTable_.slot(30, "so");
        handler_.slot(38, "", 1);
        handler_.slot(33, "");
        host_.slot(9, "qqq", 0x1234abcd5678ull);
    }

    void* pointer() { return game_.pointer(); }
    void setHandlerValid(bool valid) { handler_.setResult(38, valid ? 1 : 0); }

private:
    std::string gameFolder_;
    std::string contentFolder_;
    FakeObject game_, shared_, menu_, client_, hookTable_, handler_, host_;
};

// What one loaded DLL is connected to: a log, the console it was handed in Connect, and (from the subsystem tests on) a game interface.
struct Observer {
    CallLog log;
    RecordingConsole console{log};
    std::vector<std::string> loadLog;   // the calls made during Connect and Init
    std::unique_ptr<RecordingGame> game;
};
