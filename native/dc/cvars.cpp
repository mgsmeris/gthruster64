#include "cvars.h"

#include "data_cache.h"

namespace g64dc {
namespace {

struct Definition {
    const char* name;
    const char* defaultValue;
    int flags;
    const char* help;
    int cvarIndex;   // the Cvar the loaders read, or -1
    bool hasMin = false;
    float min = 0.0f;
    bool hasMax = false;
    float max = 0.0f;
    g64sdk::FnChangeCallback onChange = nullptr;
};

constexpr int kBytesPerMegabyte = 1 << 20;

// The stock variable's callback: a new size in megabytes becomes the data cache's size in bytes.
void onDataCacheSizeChanged(g64sdk::IConVar*, const char*, float oldValue) {
    const int megabytes = cvars().getInt(Cvar::DataCacheSize);
    if (megabytes != static_cast<int>(oldValue)) dataCache().setSize(megabytes * kBytesPerMegabyte);
}

constexpr int kFlagDevelopmentOnly = 1 << 1;
constexpr int kFlagCheat = g64sdk::FCVAR_CHEAT;
constexpr int kFlagArchive = g64sdk::FCVAR_ARCHIVE;

// Defaults: the three loading switches are on (the stock DLL defaults them to 0, reading synchronously).
const Definition kDefinitions[] = {
    {"lzma_persistent_buffer", "0", 0,
     // the help text of the stock DLLs word for word: the console reports a variable whose DLLs give it different ones
     "If set, attempt to keep a persistent buffer for the LZMA decoder dictionary. This avoids re-allocating a ~16-64meg buffer "
     "for each operation, at the expensive of keeping extra memory around when it is not in-use.", -1},
    {"mod_load_showstall", "0", 0, "1 - show hitches , 2 - show stalls", -1},
    {"mod_load_fakestall", "0", kFlagCheat, "Delay each model load by this many milliseconds", -1},
    {"mod_lock_mdls_on_load", "0", 0, "", -1},
    {"mod_trace_load", "0", 0, "", -1},
    {"mod_load_vcollide_async", "1", kFlagDevelopmentOnly, "", static_cast<int>(Cvar::LoadVCollideAsync)},
    {"mod_load_anims_async", "1", kFlagDevelopmentOnly, "", static_cast<int>(Cvar::LoadAnimsAsync)},
    {"mod_load_mesh_async", "1", kFlagDevelopmentOnly, "", static_cast<int>(Cvar::LoadMeshAsync)},
    {"mod_test_verts_not_available", "0", kFlagCheat, "", -1},
    {"mod_test_mesh_not_available", "0", kFlagCheat, "", -1},
    {"mod_test_not_available", "0", kFlagCheat, "", -1},
    {"mod_forcedata", "1", kFlagDevelopmentOnly, "Always load model data, ignoring what the caller asked for", static_cast<int>(Cvar::ForceData)},
    {"r_rootlod", "0", kFlagArchive, "", -1},
    {"datacachesize", "64", 0, "Size in megabytes of the model data cache", static_cast<int>(Cvar::DataCacheSize), true, 32.0f, true, 512.0f,
     &onDataCacheSizeChanged},
    {"mem_force_flush", "0", kFlagCheat, "Flush the cache on every map change", -1},
};

}   // namespace

CvarSet& cvars() {
    static CvarSet set;
    return set;
}

void CvarSet::createAll() {
    if (!vars_.empty()) return;
    for (const Definition& definition : kDefinitions) {
        g64sdk::ConVar::Spec spec;
        spec.name = definition.name;
        spec.defaultValue = definition.defaultValue;
        spec.flags = definition.flags;
        spec.help = definition.help;
        spec.hasMin = definition.hasMin;
        spec.min = definition.min;
        spec.hasMax = definition.hasMax;
        spec.max = definition.max;
        spec.changeCallback = definition.onChange;
        vars_.push_back(std::make_unique<g64sdk::ConVar>(spec));
        if (definition.cvarIndex >= 0) byIndex_[definition.cvarIndex] = vars_.back().get();
    }
}

void CvarSet::registerAll(void* cvarInterface) {
    createAll();
    interface_ = static_cast<g64sdk::ICvar*>(cvarInterface);
    g64sdk::ConVar::setCvar(interface_);
    if (!interface_) return;
    dllIdentifier_ = interface_->AllocateDLLIdentifier();
    g64sdk::ConCommandBase::setDllIdentifier(dllIdentifier_);
    for (const auto& var : vars_) interface_->RegisterConCommand(var.get());
}

void CvarSet::unregisterAll() {
    if (interface_) interface_->UnregisterConCommands(dllIdentifier_);
    interface_ = nullptr;
    g64sdk::ConVar::setCvar(nullptr);
}

int CvarSet::getInt(Cvar which) const {
    const g64sdk::ConVar* var = byIndex_[static_cast<int>(which)];
    return var ? var->effectiveInt() : 0;
}

void CvarSet::setInt(Cvar which, int value) {
    if (g64sdk::ConVar* var = byIndex_[static_cast<int>(which)]) var->SetValue(value);
}

}   // namespace g64dc
