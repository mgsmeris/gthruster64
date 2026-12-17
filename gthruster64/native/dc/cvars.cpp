#include "cvars.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace g64dc {
namespace {

struct ConVarObject {
    void** vtable;
    ConVarObject* next;
    bool registered;
    const char* name;
    const char* help;
    int flags;
    void** conVarVtable;
    ConVarObject* parent;
    const char* defaultValue;
    char* string;
    int stringLength;
    float floatValue;
    int intValue;
    bool hasMin;
    float minValue;
    bool hasMax;
    float maxValue;
    void* changeCallback;
    char storage[16];   // the string value; the engine never reallocates it for a number
};
static_assert(offsetof(ConVarObject, next) == 8 && offsetof(ConVarObject, name) == 24 && offsetof(ConVarObject, flags) == 40 &&
              offsetof(ConVarObject, conVarVtable) == 48 && offsetof(ConVarObject, parent) == 56 && offsetof(ConVarObject, stringLength) == 80 &&
              offsetof(ConVarObject, intValue) == 88 && offsetof(ConVarObject, changeCallback) == 112, "ConVar layout");

constexpr int kFlagDevelopmentOnly = 0x2;
constexpr int kFlagCheat = 0x4000;
constexpr int kFlagHidden = 0x10;
constexpr int kFlagPrintable = 0x80;

struct Definition {
    const char* name;
    const char* defaultValue;
    int flags;
    const char* help;
    int cvarIndex;   // the Cvar the loaders read, or -1
};

// Defaults: the three loading switches are on (the stock DLL defaults them to 0, reading synchronously).
const Definition kDefinitions[] = {
    {"lzma_persistent_buffer", "0", 0, "Keep the LZMA output buffer between decompressions", -1},
    {"mod_load_showstall", "0", 0, "Print a line when a model load stalls the game thread", -1},
    {"mod_load_fakestall", "0", kFlagCheat, "Delay each model load by this many milliseconds", -1},
    {"mod_lock_mdls_on_load", "0", 0, "", -1},
    {"mod_trace_load", "0", 0, "", -1},
    {"mod_load_vcollide_async", "1", kFlagDevelopmentOnly, "", static_cast<int>(Cvar::LoadVCollideAsync)},
    {"mod_load_anims_async", "1", kFlagDevelopmentOnly, "", static_cast<int>(Cvar::LoadAnimsAsync)},
    {"mod_load_mesh_async", "1", kFlagDevelopmentOnly, "", static_cast<int>(Cvar::LoadMeshAsync)},
    {"mod_test_verts_not_available", "0", kFlagCheat, "", -1},
    {"mod_test_mesh_not_available", "0", kFlagCheat, "", -1},
    {"mod_test_not_available", "0", kFlagCheat, "", -1},
    {"mod_forcedata", "0", kFlagDevelopmentOnly, "Always load model data, ignoring what the caller asked for", static_cast<int>(Cvar::ForceData)},
    {"r_rootlod", "0", kFlagPrintable, "", -1},
    {"datacachesize", "64", 0, "Size in megabytes of the model data cache", static_cast<int>(Cvar::DataCacheSize)},
    {"mem_force_flush", "0", kFlagCheat, "Flush the cache on every map change", -1},
};
constexpr int kDefinitionCount = static_cast<int>(sizeof(kDefinitions) / sizeof(kDefinitions[0]));

ConVarObject g_objects[kDefinitionCount];
ConVarObject* g_byIndex[static_cast<int>(Cvar::Count)];
int g_dllIdentifier;

// ---- ConCommandBase virtuals

void* destroy(ConVarObject* self, unsigned) { return self; }
bool isCommand(ConVarObject*) { return false; }
bool isFlagSet(ConVarObject* self, int flag) { return (self->flags & flag) != 0; }
void addFlags(ConVarObject* self, int flags) { self->flags |= flags; }
const char* getName(ConVarObject* self) { return self->name; }
const char* getHelpText(ConVarObject* self) { return self->help; }
bool isRegistered(ConVarObject* self) { return self->registered; }
int getDllIdentifier(ConVarObject*) { return g_dllIdentifier; }
void noop(ConVarObject*) {}

void assign(ConVarObject* self, float value) {
    self->floatValue = value;
    self->intValue = static_cast<int>(value);
    std::snprintf(self->storage, sizeof self->storage, "%g", value);
    self->string = self->storage;
    self->stringLength = static_cast<int>(std::strlen(self->storage)) + 1;
}

// ---- ConVar virtuals (IConVar::SetValue overloads)

void setValueString(ConVarObject* self, const char* value) { assign(self, value ? static_cast<float>(std::atof(value)) : 0.0f); }
void setValueFloat(ConVarObject* self, float value) { assign(self, value); }
void setValueInt(ConVarObject* self, int value) { assign(self, static_cast<float>(value)); }
void setValueColor(ConVarObject*, const void*) {}

// The SDK's order: ConCommandBase's ten virtuals, then ConVar's own.
void* g_baseVtable[16];
// IConVar: SetValue (string, float, int, color), GetName, IsFlagSet.
void* g_conVarVtable[8];

void buildVtables() {
    g_baseVtable[0] = reinterpret_cast<void*>(&destroy);
    g_baseVtable[1] = reinterpret_cast<void*>(&isCommand);
    g_baseVtable[2] = reinterpret_cast<void*>(&isFlagSet);
    g_baseVtable[3] = reinterpret_cast<void*>(&addFlags);
    g_baseVtable[4] = reinterpret_cast<void*>(&getName);
    g_baseVtable[5] = reinterpret_cast<void*>(&getHelpText);
    g_baseVtable[6] = reinterpret_cast<void*>(&isRegistered);
    g_baseVtable[7] = reinterpret_cast<void*>(&getDllIdentifier);
    g_baseVtable[8] = reinterpret_cast<void*>(&noop);   // Create
    g_baseVtable[9] = reinterpret_cast<void*>(&noop);   // Init
    g_baseVtable[10] = reinterpret_cast<void*>(&setValueString);
    g_baseVtable[11] = reinterpret_cast<void*>(&setValueFloat);
    g_baseVtable[12] = reinterpret_cast<void*>(&setValueInt);
    g_baseVtable[13] = reinterpret_cast<void*>(&setValueColor);
    g_conVarVtable[0] = reinterpret_cast<void*>(&setValueString);
    g_conVarVtable[1] = reinterpret_cast<void*>(&setValueFloat);
    g_conVarVtable[2] = reinterpret_cast<void*>(&setValueInt);
    g_conVarVtable[3] = reinterpret_cast<void*>(&setValueColor);
    g_conVarVtable[4] = reinterpret_cast<void*>(&getName);
    g_conVarVtable[5] = reinterpret_cast<void*>(&isFlagSet);
}

void initialise(ConVarObject& object, const Definition& definition) {
    std::memset(&object, 0, sizeof object);
    object.vtable = reinterpret_cast<void**>(g_baseVtable);
    object.conVarVtable = reinterpret_cast<void**>(g_conVarVtable);
    object.name = definition.name;
    object.help = definition.help;
    object.flags = definition.flags;
    object.parent = &object;
    object.defaultValue = definition.defaultValue;
    assign(&object, static_cast<float>(std::atof(definition.defaultValue)));
}

template <class R, class... A>
R callCvar(void* cvarInterface, int slot, A... args) {
    using Fn = R (*)(void*, A...);
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(cvarInterface))[slot])(cvarInterface, args...);
}

// VEngineCvar004 (docs/gmod-datacache.md 4): AllocateDLLIdentifier 5, RegisterConCommand 6, UnregisterConCommands 8.
constexpr int kAllocateDllIdentifier = 5, kRegisterConCommand = 6, kUnregisterConCommands = 8;

}   // namespace

CvarSet& cvars() {
    static CvarSet set;
    return set;
}

void CvarSet::registerAll(void* cvarInterface) {
    buildVtables();
    for (int i = 0; i < kDefinitionCount; ++i) {
        initialise(g_objects[i], kDefinitions[i]);
        if (kDefinitions[i].cvarIndex >= 0) g_byIndex[kDefinitions[i].cvarIndex] = &g_objects[i];
    }
    interface_ = cvarInterface;
    if (!interface_) return;
    dllIdentifier_ = g_dllIdentifier = callCvar<int>(interface_, kAllocateDllIdentifier);
    for (ConVarObject& object : g_objects) callCvar<void>(interface_, kRegisterConCommand, &object);
}

void CvarSet::unregisterAll() {
    if (interface_) callCvar<void>(interface_, kUnregisterConCommands, dllIdentifier_);
    interface_ = nullptr;
}

int CvarSet::getInt(Cvar which) const {
    const ConVarObject* object = g_byIndex[static_cast<int>(which)];
    return object ? object->intValue : 0;
}

void CvarSet::setInt(Cvar which, int value) {
    if (ConVarObject* object = g_byIndex[static_cast<int>(which)]) assign(object, static_cast<float>(value));
}

}   // namespace g64dc
