// Offline tests for phase P7 of the material system rewrite: the console objects, colour correction, morphs,
// material proxies, the configuration struct and the system tail slots. Everything that engine.dll or the game
// DLLs reach through a vtable is called through the raw vtable here, so a slot that moved fails a check.
// The exit code is the number of failed checks.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "color_correction.h"
#include "console.h"
#include "diag.h"
#include "gmod/material_config.h"
#include "material_dict.h"
#include "morph.h"
#include "system_tail.h"

using namespace g64ms;

// Under the names client.dll's classes have: a proxy is known by its class.
struct NamedProxy : IMaterialProxy {
    std::function<void()> onBind;
    bool Init(IMaterial*, KeyValues*) override { return true; }
    void OnBind(void*) override { if (onBind) onBind(); }
    void Release() override {}
    IMaterial* GetMaterial() override { return nullptr; }
    ~NamedProxy() override = default;
};
class CSineProxy final : public NamedProxy {};
class CEqualsProxy final : public NamedProxy {};
class CTextureTransformProxy final : public NamedProxy {};
class CAddProxy final : public NamedProxy {};

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what, int line) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

// Calls slot `slot` of the vtable at the start of `object`, the way a foreign DLL does.
template <class R, class... A>
R raw(void* object, int slot, A... args) {
    using Fn = R (*)(void*, A...);
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[slot])(object, args...);
}

// Same for functions returning a 3-byte struct: the caller passes the hidden result pointer after `this`.
Color24 rawColor(void* object, int slot, RGBX5551 in) {
    using Fn = Color24* (*)(void*, Color24*, RGBX5551);
    Color24 out{};
    reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[slot])(object, &out, in);
    return out;
}
Color24 rawColorHandle(void* object, int slot, ColorCorrectionHandle handle, RGBX5551 in) {
    using Fn = Color24* (*)(void*, Color24*, ColorCorrectionHandle, RGBX5551);
    Color24 out{};
    reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[slot])(object, &out, handle, in);
    return out;
}

RGBX5551 rgb(int r, int g, int b) {
    RGBX5551 color{};
    color.r = r;
    color.g = g;
    color.b = b;
    return color;
}

// ------------------------------------------------------------------------------------------------ console

struct FakeCvar final : ICvar {
    std::vector<ConCommandBase*> registered;
    std::map<std::string, std::string> commandLine;
    bool materialThreadAllowed = true;
    int queued = 0;
    int globalCallbacks = 0;
    int unregisterId = -1;

    bool Connect(CreateInterfaceFn) override { return true; }
    void Disconnect() override {}
    void* QueryInterface(const char*) override { return nullptr; }
    int Init() override { return 0; }
    void Shutdown() override {}
    CVarDLLIdentifier AllocateDLLIdentifier() override { return 7; }
    void RegisterConCommand(ConCommandBase* command) override { registered.push_back(command); }
    void UnregisterConCommand(ConCommandBase*) override {}
    void UnregisterConCommands(CVarDLLIdentifier id) override { unregisterId = id; }
    const char* GetCommandLineValue(const char* name) override {
        const auto it = commandLine.find(name);
        return it == commandLine.end() ? nullptr : it->second.c_str();
    }
    ConCommandBase* FindCommandBase(const char* name) override {
        for (ConCommandBase* base : registered)
            if (std::strcmp(base->GetName(), name) == 0) return base;
        return nullptr;
    }
    const ConCommandBase* FindCommandBase(const char* name) const override {
        return const_cast<FakeCvar*>(this)->FindCommandBase(name);
    }
    ConVar* FindVar(const char* name) override {
        ConCommandBase* base = FindCommandBase(name);
        return base && !base->IsCommand() ? static_cast<ConVar*>(base) : nullptr;
    }
    const ConVar* FindVar(const char* name) const override { return const_cast<FakeCvar*>(this)->FindVar(name); }
    ConCommand* FindCommand(const char*) override { return nullptr; }
    const ConCommand* FindCommand(const char*) const override { return nullptr; }
    ConCommandBase* GetCommands() override { return nullptr; }
    const ConCommandBase* GetCommands() const override { return nullptr; }
    void InstallGlobalChangeCallback(FnChangeCallback) override {}
    void RemoveGlobalChangeCallback(FnChangeCallback) override {}
    void CallGlobalChangeCallbacks(ConVar*, const char*, float) override { ++globalCallbacks; }
    void InstallConsoleDisplayFunc(IConsoleDisplayFunc*) override {}
    void RemoveConsoleDisplayFunc(IConsoleDisplayFunc*) override {}
    void ConsoleColorPrintf(const ConsoleColor&, const char*, ...) const override {}
    void ConsolePrintf(const char*, ...) const override {}
    void ConsoleDPrintf(const char*, ...) const override {}
    void RevertFlaggedConVars(int) override {}
    void InstallCVarQuery(ICvarQuery*) override {}
    bool IsMaterialThreadSetAllowed() const override { return materialThreadAllowed; }
    void QueueMaterialThreadSetValue(ConVar*, const char*) override { ++queued; }
    void QueueMaterialThreadSetValue(ConVar*, int) override { ++queued; }
    void QueueMaterialThreadSetValue(ConVar*, float) override { ++queued; }
    bool HasQueuedMaterialThreadConVarSets() const override { return queued > 0; }
    int ProcessQueuedMaterialThreadConVarSets() override { return queued; }
};

struct FakeConsoleHost final : ConsoleHost {
    std::string log;
    int released = 0, reacquired = 0, proxyDisabled = 0;
    std::string lastUsedSubstring;
    bool lastVerbose = false;
    int dumpedReferencedOnly = -1;
    std::string reloaded;
    int morphBytes = 0;
    bool hdr = false;

    void message(const char* text) override { log += text; }
    void releaseResources() override { ++released; }
    void reacquireResources() override { ++reacquired; }
    void proxyModeDisabled() override { ++proxyDisabled; }
    void printUsedMaterials(const char* substring, bool verbose) override {
        lastUsedSubstring = substring ? substring : "<null>";
        lastVerbose = verbose;
    }
    void printUsedTextures() override { log += "[usedtextures]"; }
    void reloadMaterials(const char* substring) override { reloaded = substring ? substring : "<all>"; }
    void reloadTextures() override { log += "[reloadtextures]"; }
    void reloadTexture(const char* name) override { log += std::string("[reloadtexture ") + name + "]"; }
    void dumpMaterials(bool referencedOnly) override { dumpedReferencedOnly = referencedOnly; }
    void dumpTextures() override { log += "[dumptextures]"; }
    bool hdrEnabled() override { return hdr; }
    int hwMorphMemoryBytes() override { return morphBytes; }
    void resetTextureLodOverrides() override { log += "[lodreset]"; }
    void saveTextureLodOverrides() override { log += "[lodsave]"; }
};

struct CensusRow {
    std::string name, kind, defaultValue;
    int flags = 0;
};

std::vector<std::string> splitRow(const std::string& line) {
    std::vector<std::string> cells;
    std::string cell;
    bool inCode = false;
    for (size_t i = 1; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '`') inCode = !inCode;
        if (c == '|' && !inCode) {
            cells.push_back(cell);
            cell.clear();
        } else {
            cell += c;
        }
    }
    for (std::string& text : cells) {
        const size_t begin = text.find_first_not_of(" `");
        const size_t end = text.find_last_not_of(" `");
        text = begin == std::string::npos ? "" : text.substr(begin, end - begin + 1);
    }
    return cells;
}

bool loadCensus(const std::string& path, std::vector<CensusRow>& rows, std::vector<std::string>& whitelist) {
    std::ifstream file(path);
    if (!file) return false;
    std::string line;
    bool inWhitelist = false;
    while (std::getline(file, line)) {
        if (line.rfind("| `", 0) == 0) {
            const std::vector<std::string> cells = splitRow(line);
            if (cells.size() < 4) continue;
            CensusRow row;
            row.name = cells[0];
            row.kind = cells[1];
            row.defaultValue = cells[2];
            row.flags = static_cast<int>(std::strtol(cells[3].c_str(), nullptr, 0));
            rows.push_back(row);
        }
        if (line.find("The whitelist (66 names):") != std::string::npos) {
            inWhitelist = true;
            continue;
        }
        if (inWhitelist) {
            if (line.find("Most of these belong") != std::string::npos) break;
            size_t at = 0;
            while ((at = line.find('`', at)) != std::string::npos) {
                const size_t end = line.find('`', at + 1);
                if (end == std::string::npos) break;
                whitelist.push_back(line.substr(at + 1, end - at - 1));
                at = end + 1;
            }
        }
    }
    return true;
}

CCommandLayout makeCommand(std::initializer_list<const char*> args) {
    CCommandLayout command{};
    command.argc = static_cast<int>(args.size());
    int i = 0;
    for (const char* arg : args) command.argv[i++] = arg;
    return command;
}

void dispatch(ConCommand* command, std::initializer_list<const char*> args) {
    const CCommandLayout layout = makeCommand(args);
    raw<void, const CCommandLayout&>(command, 12, layout);
}

void testConsole(const std::string& censusPath) {
    static_assert(sizeof(ConVar) == 0x80 && sizeof(ConCommand) == 0x48);
    FakeCvar cvar;
    FakeConsoleHost host;
    MaterialConsole console(host);
    CHECK(console.registerAll(&cvar));
    CHECK(console.conVarCount() == 65 && console.commandCount() == 12);
    CHECK(cvar.registered.size() == 77);

    std::vector<CensusRow> census;
    std::vector<std::string> whitelist;
    CHECK(loadCensus(censusPath, census, whitelist));
    CHECK(census.size() == 77);
    CHECK(whitelist.size() == 66);

    // The census, name by name, against what the engine was handed.
    int matched = 0;
    for (const CensusRow& row : census) {
        ConCommandBase* base = cvar.FindCommandBase(row.name.c_str());
        if (!base) {
            std::printf("  census object not registered: %s\n", row.name.c_str());
            continue;
        }
        const bool isCommand = row.kind == "ConCommand";
        const int flagsAtOffset = *reinterpret_cast<int*>(reinterpret_cast<char*>(base) + 0x28);
        bool ok = base->IsCommand() == isCommand && flagsAtOffset == row.flags;
        ok = ok && std::strcmp(*reinterpret_cast<const char**>(reinterpret_cast<char*>(base) + 0x18), row.name.c_str()) == 0;
        if (!isCommand) {
            const ConVar* var = static_cast<const ConVar*>(base);
            ok = ok && row.defaultValue == var->defaultValue() && row.defaultValue == var->getString();
        }
        if (ok) ++matched;
        else std::printf("  census mismatch: %s\n", row.name.c_str());
    }
    CHECK(matched == 77);

    std::set<std::string> registeredNames;
    for (ConCommandBase* base : cvar.registered) registeredNames.insert(base->GetName());
    CHECK(registeredNames.size() == 77);

    // The dxsupport whitelist is the census list, in the census order.
    const auto names = MaterialConsole::dxSupportNames();
    CHECK(names.size() == whitelist.size());
    bool sameWhitelist = names.size() == whitelist.size();
    for (size_t i = 0; sameWhitelist && i < names.size(); ++i) sameWhitelist = whitelist[i] == names[i];
    CHECK(sameWhitelist);

    // Layout engine.dll reads.
    ConVar* gamma = console.find("mat_monitorgamma");
    CHECK(gamma != nullptr);
    char* base = reinterpret_cast<char*>(gamma);
    CHECK(*reinterpret_cast<ConVar**>(base + 0x38) == gamma);
    CHECK(std::strcmp(*reinterpret_cast<const char**>(base + 0x48), "2.2") == 0);
    CHECK(*reinterpret_cast<int*>(base + 0x50) >= 4);
    CHECK(std::fabs(*reinterpret_cast<float*>(base + 0x54) - 2.2f) < 1e-6f);
    CHECK(*reinterpret_cast<int*>(base + 0x58) == 2);
    CHECK(*reinterpret_cast<bool*>(base + 0x5C) && *reinterpret_cast<float*>(base + 0x60) == 1.6f);
    CHECK(*reinterpret_cast<bool*>(base + 0x64) && *reinterpret_cast<float*>(base + 0x68) == 2.6f);
    CHECK(*reinterpret_cast<void**>(base + 0x70) == nullptr);
    CHECK(reinterpret_cast<void**>(base + 0x30)[0] != reinterpret_cast<void**>(base)[0]);

    // ConCommandBase slots on a ConVar and a ConCommand.
    CHECK(!raw<bool>(gamma, 1));
    CHECK(raw<bool, int>(gamma, 2, FCVAR_ARCHIVE));
    CHECK(std::strcmp(raw<const char*>(gamma, 4), "mat_monitorgamma") == 0);
    CHECK(std::strcmp(raw<const char*>(gamma, 5), "monitor gamma (typically 2.2 for CRT and 1.7 for LCD)") == 0);
    CHECK(raw<CVarDLLIdentifier>(gamma, 7) == 7);

    // IConVar sub-object: SetValue(int), SetValue(float), SetValue(const char*) in that order.
    void* iconvar = base + 0x30;
    raw<void, int>(iconvar, 0, 1);
    CHECK(gamma->getInt() == 1 && std::fabs(gamma->getFloat() - 1.6f) < 1e-6f);   // clamped up to the minimum
    raw<void, float>(iconvar, 1, 1.9f);
    CHECK(std::fabs(gamma->getFloat() - 1.9f) < 1e-6f);
    raw<void, const char*>(iconvar, 2, "9");
    CHECK(std::fabs(gamma->getFloat() - 2.6f) < 1e-6f);        // clamped to the maximum
    CHECK(std::strcmp(gamma->getString(), "2.600000") == 0);
    CHECK(std::strcmp(raw<const char*>(iconvar, 3), "mat_monitorgamma") == 0);
    CHECK(raw<bool, int>(iconvar, 4, FCVAR_ARCHIVE));

    // ConVar's own slots (10-17), including GMod's two.
    raw<void, const char*>(gamma, 10, "1.7");
    CHECK(std::fabs(gamma->getFloat() - 1.7f) < 1e-6f);
    raw<void, float>(gamma, 11, 2.0f);
    CHECK(gamma->getFloat() == 2.0f);
    raw<void, int>(gamma, 12, 2);
    float clampMe = 100.0f;
    CHECK(raw<bool, float&>(gamma, 13, clampMe) && clampMe == 2.6f);
    CHECK(gamma->effectiveInt() == 2);
    raw<void, const char*>(gamma, 16, "5");
    CHECK(gamma->effectiveInt() == 5);
    CHECK(raw<int>(gamma, 17) == FCVAR_ARCHIVE);

    // Queuing: a material-thread variable set from another thread goes to the engine instead.
    cvar.materialThreadAllowed = false;
    ConVar* threaded = nullptr;
    for (const CensusRow& row : census)
        if (row.kind == "ConVar" && (row.flags & FCVAR_MATERIAL_THREAD_MASK)) threaded = console.find(row.name);
    if (threaded) {
        threaded->SetValue("1");
        CHECK(cvar.queued == 1);
    }
    cvar.materialThreadAllowed = true;

    // Change callbacks.
    ConVar* managed = console.find("mat_managedtextures");
    CHECK(managed && managed->getInt() == 1);
    static_cast<IConVar*>(managed)->SetValue(0);
    CHECK(host.released == 1 && host.reacquired == 1);
    static_cast<IConVar*>(managed)->SetValue(0);
    CHECK(host.released == 1);
    CHECK(cvar.globalCallbacks > 0);

    ConVar* proxyMode = console.find("mat_proxy");
    static_cast<IConVar*>(proxyMode)->SetValue(2);
    CHECK(host.proxyDisabled == 0);
    static_cast<IConVar*>(proxyMode)->SetValue(0);
    CHECK(host.proxyDisabled == 1);

    ConVar* filter = console.find("mat_filtertextures");
    ConVar* mips = console.find("mat_showmiplevels");
    static_cast<IConVar*>(mips)->SetValue(1);
    CHECK(filter->getInt() == 0);
    static_cast<IConVar*>(mips)->SetValue(0);
    CHECK(filter->getInt() == 1);

    // Commands, dispatched through ConCommand slot 12.
    auto command = [&](const char* name) { return static_cast<ConCommand*>(cvar.FindCommandBase(name)); };
    CHECK(command("mat_reloadmaterial")->IsCommand());
    CHECK(!raw<bool>(command("mat_reloadmaterial"), 11));
    dispatch(command("mat_reloadmaterial"), {"mat_reloadmaterial"});
    CHECK(host.log.find("Usage: mat_reloadmaterial material_name_substring") != std::string::npos);
    dispatch(command("mat_reloadmaterial"), {"mat_reloadmaterial", "brick"});
    CHECK(host.reloaded == "brick");
    dispatch(command("mat_reloadallmaterials"), {"mat_reloadallmaterials"});
    CHECK(host.reloaded == "<all>");
    dispatch(command("mat_showmaterials"), {"mat_showmaterials", "wall"});
    CHECK(host.lastUsedSubstring == "wall" && !host.lastVerbose);
    dispatch(command("mat_showmaterialsverbose"), {"mat_showmaterialsverbose"});
    CHECK(host.lastUsedSubstring == "<null>" && host.lastVerbose);
    dispatch(command("mat_dumpmaterials"), {"mat_dumpmaterials", "1"});
    CHECK(host.dumpedReferencedOnly == 1);
    dispatch(command("mat_dumpmaterials"), {"mat_dumpmaterials"});
    CHECK(host.dumpedReferencedOnly == 0);
    host.log.clear();
    host.hdr = true;
    dispatch(command("mat_hdr_enabled"), {"mat_hdr_enabled"});
    CHECK(host.log == "HDR Enabled\n");
    host.morphBytes = 3 * 1024 + 5;
    host.log.clear();
    dispatch(command("mat_reporthwmorphmemory"), {"mat_reporthwmorphmemory"});
    CHECK(host.log == "Total HW Morph memory used: 3k\n");
    host.log.clear();
    dispatch(command("mat_reloadtexture"), {"mat_reloadtexture"});
    CHECK(host.log == "Usage: mat_reloadtexture material_name_substring\n");
    host.log.clear();
    dispatch(command("mat_reloadtexture"), {"mat_reloadtexture", "wall"});
    CHECK(host.log == "[reloadtexture wall]");
    host.log.clear();
    dispatch(command("mat_texture_list_txlod_sync"), {"mat_texture_list_txlod_sync", "save"});
    CHECK(host.log.find("[lodsave]") != std::string::npos && host.log.find("save : completed.") != std::string::npos);
    host.log.clear();
    dispatch(command("mat_texture_list_txlod_sync"), {"mat_texture_list_txlod_sync"});
    CHECK(host.log.rfind("Usage:\n  mat_texture_list_txlod_sync reset", 0) == 0);

    // dxsupport: whitelist, command line precedence, mat_dxlevel, creation of an unknown variable.
    host.log.clear();
    cvar.commandLine["mat_vsync"] = "0";
    std::vector<DxSupportEntry> entries = {{"convar.mat_vsync", "1"},       {"convar.mat_dxlevel", "95"},
                                           {"convar.not_in_the_list", "1"}, {"convar.snd_cull_duplicates", "1"},
                                           {"unrelated.key", "x"}};
    cvar.commandLine["mat_dxlevel"] = "90";
    console.applyDxSupport(entries, false);
    CHECK(console.find("mat_vsync")->getInt() == 0);
    ConVar* dxlevel = console.find("mat_dxlevel");
    CHECK(dxlevel && dxlevel->getInt() == 95);
    CHECK(host.log == " Bad convar found in dxsupport - not_in_the_list\n");
    ConVar* created = console.find("snd_cull_duplicates");
    CHECK(created && created->getInt() == 1 && cvar.FindVar("snd_cull_duplicates") == created);
    console.applyDxSupport(entries, true);
    CHECK(console.find("mat_vsync")->getInt() == 1);

    console.unregisterAll();
    CHECK(cvar.unregisterId == 7);
}

// ------------------------------------------------------------------------------------------------ colour correction

struct FakeCcHost final : ColorCorrectionHost {
    int created = 0, destroyed = 0, uploads = 0, released = 0, restored = 0;
    void* bound[kBlendSlots] = {};
    std::map<std::string, std::vector<uint8_t>> files;
    std::string warnings;
    std::vector<int> textures = std::vector<int>(64);

    void* createLookupTexture(ColorCorrectionHandle) override { return &textures[created++]; }
    void destroyLookupTexture(void*) override { ++destroyed; }
    void uploadLookupTexture(void*, const Color24*) override { ++uploads; }
    void releaseLookupTexture(void*) override { ++released; }
    void restoreLookupTexture(void*) override { ++restored; }
    void bindLookupTexture(int slot, void* texture) override { bound[slot] = texture; }
    bool readLookupFile(const char* name, std::vector<uint8_t>& bytes) override {
        const auto it = files.find(name);
        if (it == files.end()) return false;
        bytes = it->second;
        return true;
    }
    void warn(const char* text) override { warnings += text; }
};

// The SDK's weighting rule, independently: ShaderColorCorrectionInfo_t weights as the shader consumes them.
ShaderColorCorrectionInfo referenceInfo(const std::vector<float>& weights) {
    ShaderColorCorrectionInfo info{};
    double sum = 0.0;
    for (size_t i = 0; i < 4 && i < weights.size(); ++i) {
        info.lookupWeights[i] = weights[i];
        sum += weights[i];
    }
    if (sum > 0.999) {
        info.defaultWeight = 0.0f;
        for (float& w : info.lookupWeights) w = static_cast<float>(w / sum);
    } else {
        info.defaultWeight = static_cast<float>(1.0 - sum);
    }
    return info;
}

// Slots of the stock CColorCorrectionSystem vtable.
enum CcSlot {
    kInit, kShutdown, kAddLookup, kRemoveLookup, kSetLookupWeight, kGetLookupWeightIndex, kGetLookupWeightHandle,
    kLockHandle, kLock, kUnlockHandle, kUnlock, kSetLookupHandle, kSetLookup, kGetLookupHandle, kGetLookup,
    kLoadLookupHandle, kLoadLookup, kCopyLookupHandle, kCopyLookup, kResetLookup, kResetLookupHandle,
    kReleaseTextures, kRestoreTextures, kResetLookupWeights, kGetNumLookups, kConvertToColor24, kSetResetable,
    kEnable, kGetCurrent, kSlotCount
};

void testColorCorrection() {
    static_assert(kSlotCount == 29);
    FakeCcHost host;
    ColorCorrectionSystem system(host);
    void* cc = static_cast<IColorCorrectionSystem*>(&system);

    // The expansion of every 5-bit colour, against the plain formula.
    bool convertOk = true;
    for (int i = 0; i < kLookupEntries; ++i) {
        RGBX5551 color = rgb(i & 31, (i >> 5) & 31, (i >> 10) & 31);
        const Color24 got = rawColor(cc, kConvertToColor24, color);
        auto expand = [](int v) { return static_cast<uint8_t>((v << 3) | (v >> 2)); };
        convertOk = convertOk && got.r == expand(color.r) && got.g == expand(color.g) && got.b == expand(color.b);
        convertOk = convertOk && LookupIndex(color) == i;
    }
    CHECK(convertOk);
    CHECK(rawColor(cc, kConvertToColor24, rgb(31, 31, 31)).r == 255 && rawColor(cc, kConvertToColor24, rgb(0, 0, 0)).b == 0);

    raw<void>(cc, kInit);
    const ColorCorrectionHandle a = raw<ColorCorrectionHandle, const char*>(cc, kAddLookup, "night");
    const ColorCorrectionHandle b = raw<ColorCorrectionHandle, const char*>(cc, kAddLookup, "day");
    CHECK(a != kIdentityLookup && b != kIdentityLookup && a != b && host.created == 2);
    CHECK(raw<ColorCorrectionHandle, const char*>(cc, kAddLookup, "night") == kLookupExists);
    CHECK(raw<int>(cc, kGetNumLookups) == 2);

    // A new lookup is the identity.
    CHECK(rawColorHandle(cc, kGetLookupHandle, a, rgb(3, 17, 30)).g == rawColor(cc, kConvertToColor24, rgb(3, 17, 30)).g);
    CHECK(rawColorHandle(cc, kGetLookupHandle, kIdentityLookup, rgb(31, 0, 8)).r == 255);
    CHECK(rawColorHandle(cc, kGetLookupHandle, 12345, rgb(31, 0, 8)).r == 0);

    // Lock, edit, unlock uploads.
    const int uploadsBefore = host.uploads;
    raw<void, ColorCorrectionHandle>(cc, kLockHandle, a);
    raw<void, ColorCorrectionHandle, RGBX5551, Color24>(cc, kSetLookupHandle, a, rgb(1, 2, 3), Color24{9, 8, 7});
    raw<void, ColorCorrectionHandle>(cc, kUnlockHandle, a);
    CHECK(host.uploads == uploadsBefore + 1);
    const Color24 edited = rawColorHandle(cc, kGetLookupHandle, a, rgb(1, 2, 3));
    CHECK(edited.r == 9 && edited.g == 8 && edited.b == 7);
    raw<void, ColorCorrectionHandle>(cc, kResetLookupHandle, a);
    CHECK(rawColorHandle(cc, kGetLookupHandle, a, rgb(1, 2, 3)).r == rawColor(cc, kConvertToColor24, rgb(1, 2, 3)).r);

    // Weights: the larger request wins, the heaviest lookups sit in the first slots, reset starts over.
    raw<void>(cc, kResetLookupWeights);
    CHECK(raw<float, ColorCorrectionHandle>(cc, kGetLookupWeightHandle, a) == 0.0f);
    CHECK(raw<int>(cc, kGetNumLookups) == 0);
    raw<void, ColorCorrectionHandle, float>(cc, kSetLookupWeight, a, 0.25f);
    raw<void, ColorCorrectionHandle, float>(cc, kSetLookupWeight, a, 0.1f);
    CHECK(raw<float, ColorCorrectionHandle>(cc, kGetLookupWeightHandle, a) == 0.25f);
    raw<void, ColorCorrectionHandle, float>(cc, kSetLookupWeight, b, 0.5f);
    CHECK(raw<int>(cc, kGetNumLookups) == 2);
    CHECK(raw<float, int>(cc, kGetLookupWeightIndex, 0) == 0.5f && raw<float, int>(cc, kGetLookupWeightIndex, 1) == 0.25f);
    CHECK(raw<float, int>(cc, kGetLookupWeightIndex, 9) == 0.0f);
    CHECK(host.bound[0] != nullptr && host.bound[1] != nullptr && host.bound[0] != host.bound[1] && host.bound[2] == nullptr);
    raw<void, ColorCorrectionHandle, float>(cc, kSetLookupWeight, kIdentityLookup, 0.4f);
    CHECK(raw<float, int>(cc, kGetLookupWeightIndex, -1) == 0.4f);
    CHECK(raw<float, ColorCorrectionHandle>(cc, kGetLookupWeightHandle, kIdentityLookup) == 0.4f);

    ShaderColorCorrectionInfo info{};
    raw<void, ShaderColorCorrectionInfo*>(cc, kGetCurrent, &info);
    ShaderColorCorrectionInfo expected = referenceInfo({0.5f, 0.25f});
    CHECK(info.enabled && info.lookupCount == 2);
    CHECK(std::fabs(info.defaultWeight - expected.defaultWeight) < 1e-6f);
    for (int i = 0; i < 4; ++i) CHECK(std::fabs(info.lookupWeights[i] - expected.lookupWeights[i]) < 1e-6f);

    // Weights above one are normalised and leave nothing for the unlooked picture.
    raw<void, ColorCorrectionHandle, float>(cc, kSetLookupWeight, a, 1.0f);
    raw<void, ColorCorrectionHandle, float>(cc, kSetLookupWeight, b, 3.0f);
    raw<void, ShaderColorCorrectionInfo*>(cc, kGetCurrent, &info);
    expected = referenceInfo({3.0f, 1.0f});
    CHECK(info.defaultWeight == 0.0f);
    for (int i = 0; i < 4; ++i) CHECK(std::fabs(info.lookupWeights[i] - expected.lookupWeights[i]) < 1e-6f);

    // Resettable lookups go to zero, others to one.
    raw<void, ColorCorrectionHandle, bool>(cc, kSetResetable, a, false);
    raw<void>(cc, kResetLookupWeights);
    CHECK(raw<float, ColorCorrectionHandle>(cc, kGetLookupWeightHandle, a) == 1.0f);
    CHECK(raw<float, ColorCorrectionHandle>(cc, kGetLookupWeightHandle, b) == 0.0f);

    // Disabled: nothing active reported.
    raw<void, bool>(cc, kEnable, false);
    raw<void, ShaderColorCorrectionInfo*>(cc, kGetCurrent, &info);
    CHECK(!info.enabled);
    raw<void, bool>(cc, kEnable, true);

    // The default lookup ("unnamed") through the handle-less slots.
    CHECK(rawColor(cc, kGetLookup, rgb(4, 5, 6)).r == rawColor(cc, kConvertToColor24, rgb(4, 5, 6)).r);
    raw<void, RGBX5551, Color24>(cc, kSetLookup, rgb(4, 5, 6), Color24{1, 2, 3});
    CHECK(rawColor(cc, kGetLookup, rgb(4, 5, 6)).b == 3);
    raw<void>(cc, kLock);
    raw<void>(cc, kUnlock);
    raw<void>(cc, kResetLookup);
    CHECK(rawColor(cc, kGetLookup, rgb(4, 5, 6)).b == rawColor(cc, kConvertToColor24, rgb(4, 5, 6)).b);

    // Loading raw files and copying.
    std::vector<uint8_t> file(kLookupBytes, 0x42);
    host.files["cc/good.raw"] = file;
    host.files["cc/bad.raw"] = std::vector<uint8_t>(100, 1);
    raw<void, ColorCorrectionHandle, const char*>(cc, kLoadLookupHandle, a, "cc/good.raw");
    CHECK(rawColorHandle(cc, kGetLookupHandle, a, rgb(7, 7, 7)).g == 0x42);
    raw<void, ColorCorrectionHandle, const char*>(cc, kLoadLookupHandle, a, "cc/bad.raw");
    CHECK(host.warnings == "CColorCorrectionSystem: Raw file 'cc/bad.raw' has bad size (100)\n");
    raw<void, const char*>(cc, kLoadLookup, "cc/good.raw");
    std::vector<Color24> table(kLookupEntries, Color24{5, 6, 7});
    raw<void, ColorCorrectionHandle, const Color24*>(cc, kCopyLookupHandle, b, table.data());
    CHECK(rawColorHandle(cc, kGetLookupHandle, b, rgb(31, 31, 31)).b == 7);
    raw<void, const Color24*>(cc, kCopyLookup, table.data());

    raw<void>(cc, kReleaseTextures);
    raw<void>(cc, kRestoreTextures);
    CHECK(host.released == host.created && host.restored == host.created);
    CHECK(raw<bool, ColorCorrectionHandle>(cc, kRemoveLookup, b));
    CHECK(!raw<bool, ColorCorrectionHandle>(cc, kRemoveLookup, b));
    raw<void>(cc, kShutdown);
    CHECK(host.destroyed == host.created);
}

// ------------------------------------------------------------------------------------------------ morphs

struct FakeMorphHost final : MorphHost {
    std::vector<std::string> targets;
    std::string warnings;
    MorphTileConstants last{};
    int materials = 0, passes = 0, ends = 0, forwarded = 0, destroyedTargets = 0, released = 0;
    int weightDraws = 0, lastDrawPosition = -1;
    std::vector<int> lastActive;
    bool drawOk = true;

    void* createRenderTarget(const char* name, int, int) override {
        targets.push_back(name);
        return &targets.back();
    }
    void destroyRenderTarget(void*) override { ++destroyedTargets; }
    int textureWidth(void*) override { return 512; }
    int textureHeight(void*) override { return 512; }
    int textureBytes(void* target) override { return target == &targets[0] ? 2 * 1024 * 1024 : 16 * 1024; }
    bool createMaterials() override {
        ++materials;
        return true;
    }
    void destroyMaterials() override { --materials; }
    void forwardUnresolved() override { ++forwarded; }
    void beginPass(MorphList&) override { ++passes; }
    bool drawWeights(int position, Morph&, std::span<const MorphWeight>, std::span<const int> active) override {
        ++weightDraws;
        lastDrawPosition = position;
        lastActive.assign(active.begin(), active.end());
        return drawOk;
    }
    void endPass(MorphList&, const MorphActiveTargets&) override { ++ends; }
    void setTileConstants(const MorphTileConstants& constants) override { last = constants; }
    void releaseMorph(Morph&) override { ++released; }
    void warn(const char* text) override { warnings += text; }
};

void testMorphs() {
    FakeMorphHost host;
    host.targets.reserve(8);
    MorphManager manager(host);
    void* mgr = static_cast<GmodMorphMgr*>(&manager);

    raw<void>(mgr, 1);
    CHECK(host.targets.size() == 2 && host.targets[0] == "_rt_MorphAccumulator" && host.targets[1] == "_rt_MorphWeight");
    CHECK(raw<void*>(mgr, 5) == &host.targets[0] && raw<void*>(mgr, 6) == &host.targets[1]);
    raw<void>(mgr, 3);
    CHECK(host.materials == 1);
    raw<void>(mgr, 0);
    CHECK(host.forwarded == 1);
    CHECK(raw<int>(mgr, 9) == 4);

    GmodMorph* morph = raw<GmodMorph*>(mgr, 7);
    CHECK(morph != nullptr);
    void* m = morph;
    raw<void, int>(m, 3, kMorphPosition | kMorphNormal | kMorphSpeed | kMorphSide);
    CHECK(raw<int>(m, 5) == (kMorphPosition | kMorphNormal | kMorphSpeed | kMorphSide));
    raw<void, float>(m, 0, 2.0f);
    MorphVertexInfo v{};
    v.morphTargetId = 3;
    v.positionDelta[0] = 1.0f;
    v.normalDelta[2] = -0.5f;
    v.speed = 1.0f;
    v.side = 0.5f;
    for (int id : {9, 2, 5, 3, 258}) {
        v.vertexId = id;
        raw<void, const MorphVertexInfo&>(m, 1, v);
    }
    raw<void>(m, 2);
    const Morph& concrete = *static_cast<Morph*>(morph);
    const auto& targets = concrete.targets();
    CHECK(targets.size() == 1 && targets.at(3).size() == 5);
    CHECK(targets.at(3)[0].vertexId == 2 && targets.at(3)[1].vertexId == 3 && targets.at(3)[2].vertexId == 5 && targets.at(3)[4].vertexId == 258);
    CHECK(concrete.floatToFixedScale() == 2.0f);

    // The texture data: vertices 2, 3, 5, 9 are in column 0, vertex 258 is row 2 of column 1; runs are consecutive rows.
    const MorphTextures& textures = concrete.textures();
    CHECK(textures.deltaWidth == 4 && textures.height == 256 && textures.sideSpeedWidth() == 2);
    CHECK(textures.deltaScale == 16384.0f);
    CHECK(textures.runs.size() == 4);
    CHECK(textures.runs[0].firstRow == 2 && textures.runs[0].rowCount == 2 && textures.runs[0].column == 0);
    CHECK(textures.runs[1].firstRow == 5 && textures.runs[1].rowCount == 1);
    CHECK(textures.runs[3].column == 1 && textures.runs[3].firstRow == 2);
    const size_t texel = (static_cast<size_t>(2) * textures.deltaWidth + 0) * 4;
    CHECK(textures.delta[texel] == 0x7FFF + 2 && textures.delta[texel + 1] == 0x7FFF);
    CHECK(textures.delta[texel + 4 + 2] == 0x7FFF - 1);
    CHECK(textures.sideSpeed[(static_cast<size_t>(2) * textures.sideSpeedWidth()) * 4] == 127);
    CHECK(textures.sideSpeed[(static_cast<size_t>(2) * textures.sideSpeedWidth()) * 4 + 1] == 255);
    CHECK(concrete.textureBytes() == textures.delta.size() * 2 + textures.sideSpeed.size());

    const int expectedBytes = static_cast<int>(concrete.textureBytes()) + 2 * 1024 * 1024 + 16 * 1024;
    CHECK(manager.hardwareMemoryBytes() == expectedBytes);

    // Weights: a target draws when one of its four floats reaches 0.001; targets without data never do.
    MorphWeight weights[5] = {};
    weights[3].pairDelayed = -0.002f;
    weights[1].current = 1.0f;
    weights[4].current = 0.0005f;
    std::vector<int> active;
    concrete.collectActiveTargets(weights, active);
    CHECK(active.size() == 1 && active[0] == 3);

    MorphList* list = raw<MorphList*>(mgr, 15);
    CHECK(list != nullptr && list->count == 0);
    raw<void, MorphList*>(mgr, 10, list);
    CHECK(host.passes == 1);
    raw<void, MorphList*, GmodMorph*, int, const MorphWeight*>(mgr, 12, list, morph, 5, weights);
    CHECK(list->count == 1 && list->morphs[0] == morph);
    CHECK(host.weightDraws == 1 && host.lastDrawPosition == 0 && host.lastActive == std::vector<int>{3});
    raw<void, MorphList*>(mgr, 11, list);
    CHECK(host.ends == 1);

    // A morph with nothing active stays out of the list.
    MorphWeight idle[5] = {};
    raw<void, MorphList*, GmodMorph*, int, const MorphWeight*>(mgr, 12, list, morph, 5, idle);
    CHECK(list->count == 1 && host.weightDraws == 1);

    // The accumulator tile and the stock texture coordinate formula.
    float uv[2] = {};
    CHECK(raw<bool, MorphList*, float*, GmodMorph*, int>(mgr, 14, list, uv, morph, 0));
    CHECK(std::fabs(uv[0] - 0.5f / 512.0f) < 1e-9f && std::fabs(uv[1] - 0.5f / 512.0f) < 1e-9f);
    CHECK(raw<bool, MorphList*, float*, GmodMorph*, int>(mgr, 14, list, uv, morph, 300));
    CHECK(std::fabs(uv[0] - (2.0f + 0.5f) / 512.0f) < 1e-9f);
    CHECK(std::fabs(uv[1] - ((0.0f - 1.0f) * 256.0f + 300.0f + 0.5f) / 512.0f) < 1e-9f);
    raw<void, const MorphList&>(m, 4, *list);
    CHECK(host.last.tileWidth == 256 && host.last.fieldCount == 2 && host.last.rowOffset == 0 && host.last.columnOffset == 0);

    // A fifth morph is refused with the stock message.
    std::vector<GmodMorph*> more;
    for (int i = 0; i < 4; ++i) {
        more.push_back(raw<GmodMorph*>(mgr, 7));
        void* extra = more.back();
        raw<void, int>(extra, 3, kMorphPosition);
        raw<void, float>(extra, 0, 1.0f);
        v.vertexId = 0;
        raw<void, const MorphVertexInfo&>(extra, 1, v);
        raw<void>(extra, 2);
        raw<void, MorphList*, GmodMorph*, int, const MorphWeight*>(mgr, 12, list, more.back(), 5, weights);
    }
    CHECK(list->count == 4);
    CHECK(host.warnings == "Attempted to morph too many meshes in a single model!\n");
    raw<void, const MorphList&>(more[1], 4, *list);
    CHECK(host.last.rowOffset == 256 && host.last.columnOffset == 0);
    raw<void, const MorphList&>(more[0], 4, *list);
    CHECK(host.last.rowOffset == 0 && host.last.columnOffset == 256);

    int frameBefore = manager.frame();
    raw<void>(mgr, 13);
    CHECK(manager.frame() == frameBefore + 1);

    raw<void, GmodMorph*>(mgr, 8, morph);
    for (GmodMorph* extra : more) raw<void, GmodMorph*>(mgr, 8, extra);
    CHECK(host.released == 5);
    CHECK(manager.hardwareMemoryBytes() == 2 * 1024 * 1024 + 16 * 1024);
    raw<void, MorphList*>(mgr, 16, list);
    raw<void>(mgr, 4);
    CHECK(host.materials == 0);
    raw<void>(mgr, 2);
    CHECK(host.destroyedTargets == 2 && raw<void*>(mgr, 5) == nullptr);
}

// ------------------------------------------------------------------------------------------------ proxies

struct MemSource final : VmtFileSource {
    std::map<std::string, std::string> files;
    bool read(std::string_view path, std::vector<char>& bytes) override {
        const auto it = files.find(std::string(path));
        if (it == files.end()) return false;
        bytes.assign(it->second.begin(), it->second.end());
        return true;
    }
};

struct FakeProxy final : IMaterialProxy {
    std::string name;
    bool initOk = true;
    int binds = 0;
    IMaterial* material = nullptr;
    bool Init(IMaterial* m, KeyValues*) override {
        material = m;
        return initOk;
    }
    void OnBind(void*) override { ++binds; }
    void Release() override {}
    IMaterial* GetMaterial() override { return material; }
    ~FakeProxy() override = default;
};

struct FakeFactory final : IMaterialProxyFactory {
    std::vector<std::unique_ptr<FakeProxy>> made;
    std::set<std::string> failing;
    int deleted = 0;
    IMaterialProxy* CreateProxy(const char* proxyName) override {
        if (std::strcmp(proxyName, "Unknown") == 0) return nullptr;
        made.push_back(std::make_unique<FakeProxy>());
        made.back()->name = proxyName;
        made.back()->initOk = !failing.count(proxyName);
        return made.back().get();
    }
    void DeleteProxy(IMaterialProxy*) override { ++deleted; }
};

struct FakeBridge final : ProxyKeyValuesBridge {
    int built = 0, released = 0;
    KeyValues* build(const VmtDoc&, uint32_t) override {
        ++built;
        return reinterpret_cast<KeyValues*>(this);
    }
    void release(KeyValues*) override { ++released; }
    std::unique_ptr<VmtDoc> read(KeyValues&) override { return nullptr; }
};

// `lua` names the class Lua has taken over: another one is made for it.
struct NamedFactory final : IMaterialProxyFactory {
    std::vector<std::unique_ptr<NamedProxy>> made;
    std::string lua;
    IMaterialProxy* CreateProxy(const char* name) override {
        const std::string_view asked = name;
        if (asked == lua) made.push_back(std::make_unique<NamedProxy>());
        else if (asked == "Sine") made.push_back(std::make_unique<CSineProxy>());
        else if (asked == "Equals") made.push_back(std::make_unique<CEqualsProxy>());
        else if (asked == "TextureTransform") made.push_back(std::make_unique<CTextureTransformProxy>());
        else if (asked == "Add") made.push_back(std::make_unique<CAddProxy>());
        else return nullptr;
        return made.back().get();
    }
    void DeleteProxy(IMaterialProxy* proxy) override { std::erase_if(made, [&](const auto& own) { return own.get() == proxy; }); }
};

void testRepeatableProxies() {
    NamedFactory factory;
    FakeBridge bridge;
    MaterialProxyHost host;
    host.setFactory(&factory);
    host.setBridge(&bridge);
    const auto repeatable = [&](const char* proxies) {
        const std::string text = std::string("\"UnlitGeneric\" { \"Proxies\" { ") + proxies + " } }";
        VmtDoc doc;
        doc.parseOwned(std::vector<char>(text.begin(), text.end()));
        MaterialProxySet set;
        set.build(host, nullptr, "any", doc);
        return set.repeatable();
    };
    CHECK(repeatable(""));
    CHECK(repeatable("\"UseHighlight\" { }"));   // nobody makes one: nothing runs
    CHECK(repeatable("\"Sine\" { \"sineperiod\" \"8\" \"resultVar\" \"$pos[0]\" } \"Sine\" { \"sineperiod\" \"9\" \"resultVar\" \"$pos[1]\" }"
                     "\"TextureTransform\" { \"translateVar\" \"$pos\" \"resultVar\" \"$basetexturetransform\" }"));
    CHECK(repeatable("\"Sine\" { \"resultVar\" \"$a\" } \"Equals\" { \"srcVar1\" \"$a\" \"resultVar\" \"$color[1]\" }"));
    // What one reads is written later, or by itself: the second run differs from the first.
    CHECK(!repeatable("\"Equals\" { \"srcVar1\" \"$a\" \"resultVar\" \"$color[1]\" } \"Sine\" { \"resultVar\" \"$A[2]\" }"));
    CHECK(!repeatable("\"Sine\" { \"timeoffset\" \"$a\" \"resultVar\" \"$a\" }"));
    CHECK(!repeatable("\"Add\" { \"srcVar1\" \"$a\" \"srcVar2\" \"$b\" \"resultVar\" \"$c\" }"));
    factory.lua = "Sine";
    CHECK(!repeatable("\"Sine\" { \"resultVar\" \"$a\" }"));

    // A proxy may end the set it runs in.
    MaterialProxySet set;
    std::vector<std::unique_ptr<NamedProxy>> kept;
    NamedFactory own;
    int later = 0;
    for (const char* name : {"Sine", "Equals"}) set.add(own.CreateProxy(name), &own);
    CHECK(!set.repeatable());
    own.made[0]->onBind = [&] { kept.swap(own.made); set.release(); };
    own.made[1]->onBind = [&] { ++later; };
    set.bind(nullptr);
    CHECK(set.empty() && later == 0);
}

std::vector<std::string> g_warnings;
void collectWarning(const char* text) { g_warnings.push_back(text); }

MapShaderCatalog makeCatalog() {
    MapShaderCatalog catalog;
    for (const char* name : {"UnlitGeneric", "Wireframe"}) {
        ShaderDef def;
        def.name = name;
        def.params = {{"$basetexture"}};
        catalog.add(std::move(def));
    }
    return catalog;
}

class NullTailHost final : public SystemTailHost {
public:
    int threadModeValue = 0;
    bool tooLarge = false;
    bool unloadTest = false;
    int waited = 0, flushed = 0, uncached = 0;
    std::string log;
    bool renderQueueTooLarge() override { return tooLarge; }
    void waitForRenderQueue() override { ++waited; }
    void flushRenderQueue() override { ++flushed; }
    bool textureExists(const char* name) override { return std::strcmp(name, "known") == 0; }
    bool unloadTestEnabled() override { return unloadTest; }
    int threadMode() override { return threadModeValue; }
    void uncacheUnusedMaterials() override { ++uncached; }
    void message(const char* text) override { log += text; }
};

void testProxiesAndTail() {
    SetWarnSink(&collectWarning);
    MemSource files;
    files.files["materials/fx/pulse.vmt"] =
        "\"UnlitGeneric\" { \"$basetexture\" \"a\" \"Proxies\" { \"Sine\" { \"a\" 1 } \"Unknown\" { } \"Bad\" { } "
        "\"PlayerLogo\" { } \"Sine\" { } } }";
    files.files["materials/decals/playerlogox.vmt"] =
        "\"UnlitGeneric\" { \"Proxies\" { \"AnimatedTexture\" { } \"Sine\" { } } }";
    files.files["materials/decals/rendershadow.vmt"] = "\"UnlitGeneric\" { \"Proxies\" { \"Shadow\" { } \"Sine\" { } } }";
    files.files["materials/plain.vmt"] = "\"UnlitGeneric\" { \"$basetexture\" \"b\" }";
    MapShaderCatalog catalog = makeCatalog();
    MaterialDict dict(files, catalog);
    FakeFactory factory;
    factory.failing.insert("Bad");
    FakeBridge bridge;
    NullTailHost tailHost;
    SystemTail tail(dict, tailHost);

    // Without a factory a material gets no proxies; slot 55/56 round trip.
    CHECK(tail.getProxyFactory() == nullptr);
    Material* before = dict.find("plain", "x", true);
    CHECK(before && !before->HasProxy());
    tail.setProxyFactory(&factory);
    dict.proxyHost().setBridge(&bridge);
    CHECK(tail.getProxyFactory() == &factory);

    Material* pulse = dict.find("fx/pulse", "x", true);
    CHECK(pulse && pulse->HasProxy());
    // Sine, (Unknown skipped silently), Bad deleted, PlayerLogo refused, Sine: two proxies live.
    int live = 0;
    for (auto& proxy : factory.made) live += proxy->initOk && proxy->name != "Unknown";
    CHECK(live == 2);   // the two Sine proxies; Bad failed, PlayerLogo was never created
    CHECK(factory.deleted == 1);
    CHECK(bridge.built == bridge.released && bridge.built == 3);
    pulse->CallBindProxy(nullptr);
    int bound = 0;
    for (auto& proxy : factory.made) bound += proxy->binds;
    CHECK(bound == 2);
    bool warnedBad = false, warnedLogo = false;
    for (const std::string& w : g_warnings) {
        warnedBad = warnedBad || w == "Error: Material \"fx/pulse\" : proxy \"Bad\" unable to initialize!\n";
        warnedLogo = warnedLogo || w == "PlayerLogo matproxy is not allowed on material fx/pulse!\n";
    }
    CHECK(warnedBad && warnedLogo);

    const int deletedBeforeUncache = factory.deleted;
    pulse->Uncache();
    CHECK(!pulse->HasProxy() && factory.deleted == deletedBeforeUncache + 2);

    Material* logo = dict.find("decals/playerlogox", "x", true);
    CHECK(logo && logo->HasProxy());
    bool warnedLogoSine = false;
    for (const std::string& w : g_warnings) warnedLogoSine = warnedLogoSine || w == "Sine matproxy is not allowed on playerlogo material!\n";
    CHECK(warnedLogoSine);
    Material* shadow = dict.find("decals/rendershadow", "x", true);
    CHECK(shadow && shadow->HasProxy());
    CHECK(MaterialProxySet::allowed("decals/rendermodelshadow", "ShadowModel") &&
          !MaterialProxySet::allowed("decals/rendermodelshadow", "Shadow"));
    CHECK(MaterialProxySet::allowed("any", "Sine") && !MaterialProxySet::allowed("any", "PlayerLogo"));

    // The IMaterialProxy / factory vtables as client.dll calls them.
    FakeProxy proxy;
    void* p = static_cast<IMaterialProxy*>(&proxy);
    CHECK(raw<bool, IMaterial*, KeyValues*>(p, 0, pulse, nullptr) && proxy.material == pulse);
    raw<void, void*>(p, 1, nullptr);
    CHECK(proxy.binds == 1 && raw<IMaterial*>(p, 3) == pulse);
    void* f = static_cast<IMaterialProxyFactory*>(&factory);
    CHECK(raw<IMaterialProxy*, const char*>(f, 0, "Unknown") == nullptr);
    raw<void, IMaterialProxy*>(f, 1, &proxy);

    // System tail: missing names, texture lookup, flush, ClearMissing, the stored flag.
    CHECK(!tail.isMissing("fx/ghost"));
    tail.noteMissing("fx/ghost");
    CHECK(tail.isMissing("FX\\Ghost") && !tail.isMissing("fx/other"));
    dict.find("nonexistent/material", "x", true);
    CHECK(tail.isMissing("nonexistent/material"));
    CHECK(tail.textureExistsByName("known") && !tail.textureExistsByName("unknown"));
    CHECK(tail.errorMaterialRealTimeVersion() == dict.errorMaterial());

    tailHost.log.clear();
    tail.flushIfRenderQueueTooLarge();
    CHECK(tailHost.flushed == 0);
    tailHost.tooLarge = true;
    tail.flushIfRenderQueueTooLarge();
    CHECK(tailHost.waited == 1 && tailHost.flushed == 1 && tailHost.log.rfind("Render queue too large, flushing!", 0) == 0);

    tail.clearMissing(false);
    CHECK(!tail.isMissing("fx/ghost") && tailHost.uncached == 0);
    tail.noteMissing("again");
    tailHost.unloadTest = true;
    tailHost.threadModeValue = 1;
    tailHost.log.clear();
    const size_t before2 = dict.count();
    tail.clearMissing(true);
    CHECK(!tail.isMissing("again") && tailHost.uncached == 1);
    CHECK(tailHost.log == "GMOD_ClearMissing during multicore!\n");
    CHECK(dict.count() < before2 && dict.errorMaterial() != nullptr);
    CHECK(tail.flag());
    tail.setFlag(false);
    CHECK(!tail.flag());
    SetWarnSink(nullptr);
}

// ------------------------------------------------------------------------------------------------ config

void testConfig() {
    static const uint8_t kStock[0x7C] = {
        0x80, 0x02, 0x00, 0x00, 0xe0, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x00,
        0xcd, 0xcc, 0x0c, 0x40, 0x00, 0x00, 0x80, 0x41, 0x00, 0x00, 0x7f, 0x43, 0x00, 0x00, 0x20, 0x40,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x68, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbf,
        0x00, 0x00, 0x80, 0xc8, 0x00, 0x00, 0x00, 0x3f, 0x00, 0x00, 0x80, 0x48, 0x00, 0x05, 0x00, 0x00,
        0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
    };
    MaterialSystemConfig config;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&config);
    for (size_t i = 0; i < sizeof(kStock); ++i)
        if (bytes[i] != kStock[i]) std::printf("  config byte %zx: %02x, stock %02x\n", i, bytes[i], kStock[i]);
    CHECK(std::memcmp(&config, kStock, sizeof(kStock)) == 0);
    CHECK(std::strcmp(kMaterialSystemConfigVersion, "VMaterialSystemConfig002") == 0);
    config.setFlag(kConfigWindowed, true);
    CHECK(config.windowed() && config.waitForVSync() == false);
}

}   // namespace

int main(int argc, char** argv) {
    const std::string census = argc > 1 ? argv[1] : "..\\docs\\gmod-materialsystem-cvars.md";
    testConsole(census);
    testColorCorrection();
    testMorphs();
    testProxiesAndTail();
    testRepeatableProxies();
    testConfig();
    std::printf("p7test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed;
}
