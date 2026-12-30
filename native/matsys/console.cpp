#include "console.h"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace g64ms {

namespace {

#include "console_census.inc"

// The 66 names the stock DLL lets dxsupport touch (whitelist at RVA 0xDB100).
constexpr const char* kDxSupportNames[] = {
    "cl_detaildist", "cl_detailfade", "cl_ejectbrass", "dsp_off", "dsp_slow_cpu", "mat_antialias",
    "mat_aaquality", "mat_bumpmap", "mat_colorcorrection", "mat_depthbias_decal", "mat_depthbias_normal",
    "mat_disable_ps_patch", "mat_forceaniso", "mat_forcehardwaresync", "mat_forcemanagedtextureintohardware",
    "mat_hdr_level", "mat_picmip", "mat_reducefillrate", "mat_reduceparticles", "mat_slopescaledepthbias_decal",
    "mat_slopescaledepthbias_normal", "mat_softwarelighting", "mat_specular", "mat_trilinear", "mat_vsync",
    "r_VehicleViewDampen", "r_dopixelvisibility", "r_drawdetailprops", "r_drawflecks", "r_drawmodeldecals",
    "r_dynamic", "r_lightcache_zbuffercache", "r_fastzreject", "r_overlayfademax", "r_overlayfademin",
    "r_rootlod", "r_screenfademaxsize", "r_screenfademinsize", "r_shadowrendertotexture", "r_shadows",
    "r_waterforceexpensive", "r_waterforcereflectentities", "sv_alternateticks", "mat_dxlevel",
    "mat_fallbackEyeRefract20", "r_shader_srgb", "mat_motion_blur_enabled", "r_flashlightdepthtexture",
    "mat_disablehwmorph", "r_portal_stencil_depth", "cl_blobbyshadows", "r_flex", "r_drawropes",
    "props_break_max_pieces", "cl_ragdoll_fade_time", "cl_ragdoll_forcefade", "tf_impactwatertimeenable",
    "fx_drawimpactdebris", "fx_drawimpactdust", "fx_drawmetalspark", "mem_min_heapsize", "mem_max_heapsize",
    "mem_max_heapsize_dedicated", "snd_spatialize_roundrobin", "snd_cull_duplicates", "cl_particle_retire_cost",
};

constexpr std::string_view kDxSupportPrefix = "convar.";
constexpr const char* kUsageReloadMaterial =
    "Usage: mat_reloadmaterial material_name_substring\n   or  mat_reloadmaterial substring1*substring2*...*substringN\n";
constexpr const char* kUsageReloadTexture = "Usage: mat_reloadtexture material_name_substring\n";
constexpr const char* kUsageTextureLodSync =
    "Usage:\n  mat_texture_list_txlod_sync reset - resets all run-time changes to LOD overrides;\n"
    "  mat_texture_list_txlod_sync save  - saves all changes to material content files.\n";

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

bool startsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && equalsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

bool isDxSupportName(std::string_view name) {
    for (const char* allowed : kDxSupportNames)
        if (equalsIgnoreCase(name, allowed)) return true;
    return false;
}

}   // namespace

class MaterialConsole::CommandHandler final : public ICommandCallback {
public:
    CommandHandler(MaterialConsole& owner, CommandAction action) : owner_(owner), action_(action) {}
    void CommandCallback(const CCommandLayout& command) override { owner_.runCommand(action_, command); }

private:
    MaterialConsole& owner_;
    CommandAction action_;
};

MaterialConsole::MaterialConsole(ConsoleHost& host) : host_(host) {
    for (const ConVarRow& row : kConVarRows) {
        ConVar::Spec spec;
        spec.name = row.name;
        spec.defaultValue = row.defaultValue;
        spec.flags = row.flags;
        spec.help = row.help;
        spec.hasMin = row.hasMin;
        spec.min = row.min;
        spec.hasMax = row.hasMax;
        spec.max = row.max;
        spec.changeCallback = changeCallbackFor(row.onChange);
        conVars_.push_back(std::make_unique<ConVar>(spec));
        byName_.emplace(conVars_.back()->GetName(), conVars_.back().get());
    }
    for (const CommandRow& row : kCommandRows) {
        handlers_.push_back(std::make_unique<CommandHandler>(*this, row.action));
        commands_.push_back(std::make_unique<ConCommand>(row.name, handlers_.back().get(), row.help, row.flags));
    }
}

MaterialConsole::~MaterialConsole() {
    unregisterAll();
    if (active_ == this) active_ = nullptr;
}

std::span<const ConVarRow> MaterialConsole::conVarRows() const {
    return kConVarRows;
}

std::span<const CommandRow> MaterialConsole::commandRows() const {
    return kCommandRows;
}

std::span<const char* const> MaterialConsole::dxSupportNames() {
    return kDxSupportNames;
}

FnChangeCallback MaterialConsole::changeCallbackFor(ChangeAction action) {
    switch (action) {
        case ChangeAction::ManagedTextures: return &onManagedTexturesChanged;
        case ChangeAction::ProxyMode: return &onProxyModeChanged;
        case ChangeAction::ShowMipLevels: return &onShowMipLevelsChanged;
        case ChangeAction::None: break;
    }
    return nullptr;
}

void MaterialConsole::registerOne(ConCommandBase* object) {
    cvar_->RegisterConCommand(object);
}

bool MaterialConsole::registerAll(ICvar* cvar) {
    if (!cvar) return false;
    if (registered_) return true;
    cvar_ = cvar;
    active_ = this;
    ConVar::setCvar(cvar);
    ConCommandBase::setDllIdentifier(cvar->AllocateDLLIdentifier());
    for (auto& var : conVars_) registerOne(var.get());
    for (auto& command : commands_) registerOne(command.get());
    registered_ = true;
    return true;
}

void MaterialConsole::unregisterAll() {
    if (!registered_) return;
    cvar_->UnregisterConCommands(commands_.front()->GetDLLIdentifier());
    registered_ = false;
}

ConVar* MaterialConsole::find(std::string_view name) const {
    const auto found = byName_.find(name);
    return found == byName_.end() ? nullptr : found->second;
}

void MaterialConsole::say(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    host_.message(text);
}

// ---- change callbacks. The stock ones read the variable's own value through a global; here it comes from `var`.

void MaterialConsole::onManagedTexturesChanged(IConVar* var, const char*, float oldFloatValue) {
    const bool enabled = static_cast<ConVar*>(var)->effectiveInt() != 0;
    const bool wasEnabled = oldFloatValue != 0.0f;
    if (!active_ || enabled == wasEnabled) return;
    active_->host_.releaseResources();
    active_->host_.reacquireResources();
}

void MaterialConsole::onProxyModeChanged(IConVar* var, const char*, float oldFloatValue) {
    const int mode = static_cast<ConVar*>(var)->effectiveInt();
    if (!active_ || mode != 0 || static_cast<int>(oldFloatValue) == 0) return;
    active_->host_.proxyModeDisabled();
}

// The mip-level visualisation needs unfiltered textures: filtering follows "no visualisation".
void MaterialConsole::onShowMipLevelsChanged(IConVar* var, const char*, float) {
    if (!active_) return;
    if (ConVar* filter = active_->find("mat_filtertextures"))
        filter->SetValue(static_cast<ConVar*>(var)->effectiveInt() == 0 ? 1 : 0);
}

// ---- commands

void MaterialConsole::runCommand(CommandAction action, const CCommandLayout& command) {
    switch (action) {
        case CommandAction::DumpMaterials:
            host_.dumpMaterials(command.argc > 1 && std::atoi(command.argv[1]) > 0);
            break;
        case CommandAction::DumpTextures: host_.dumpTextures(); break;
        case CommandAction::ReportHdr: say(host_.hdrEnabled() ? "HDR Enabled\n" : "HDR Disabled\n"); break;
        case CommandAction::ReportHwMorphMemory:
            say("Total HW Morph memory used: %dk\n", host_.hwMorphMemoryBytes() / 1024);
            break;
        case CommandAction::TextureLodSync: runTextureLodSync(command); break;
        case CommandAction::ReloadAllMaterials: host_.reloadMaterials(nullptr); break;
        case CommandAction::ReloadMaterial:
            if (command.argc == 2) host_.reloadMaterials(command.argv[1]);
            else say(kUsageReloadMaterial);
            break;
        case CommandAction::ReloadTextures: host_.reloadTextures(); break;
        case CommandAction::ReloadTexture:
            if (command.argc == 2) host_.reloadTexture(command.argv[1]);
            else say(kUsageReloadTexture);
            break;
        case CommandAction::ShowMaterials: host_.printUsedMaterials(command.argc > 1 ? command.argv[1] : nullptr, false); break;
        case CommandAction::ShowMaterialsVerbose:
            host_.printUsedMaterials(command.argc > 1 ? command.argv[1] : nullptr, true);
            break;
        case CommandAction::ShowTextures: host_.printUsedTextures(); break;
    }
}

void MaterialConsole::runTextureLodSync(const CCommandLayout& command) {
    if (command.argc != 2) {
        say(kUsageTextureLodSync);
        return;
    }
    // Stock resets or saves the run-time LOD overrides of the texture list. There are none here (ITexture::ForceLODOverride is not
    // served), so neither is done, and the answer says so.
    const char* subcommand = command.argv[1];
    if (equalsIgnoreCase(subcommand, "reset") || equalsIgnoreCase(subcommand, "save"))
        say("mat_texture_list_txlod_sync %s : texture LOD overrides are not supported.\n", subcommand);
    else
        say(kUsageTextureLodSync);
}

// ---- dxsupport

void MaterialConsole::applyDxSupport(std::span<const DxSupportEntry> entries, bool forceAll) {
    for (const DxSupportEntry& entry : entries) {
        if (!startsWithIgnoreCase(entry.key, kDxSupportPrefix)) continue;
        const std::string name(entry.key.substr(kDxSupportPrefix.size()));
        if (!isDxSupportName(name)) {
            say(" Bad convar found in dxsupport - %s\n", name.c_str());
            continue;
        }
        if (!forceAll && !equalsIgnoreCase(name, "mat_dxlevel") && cvar_->GetCommandLineValue(name.c_str())) continue;

        const std::string value(entry.value);
        ConVar* var = cvar_->FindVar(name.c_str());
        if (!var) {
            ownedStrings_.push_back(name);
            const char* ownedName = ownedStrings_.back().c_str();
            ownedStrings_.push_back(value);
            ConVar::Spec spec;
            spec.name = ownedName;
            spec.defaultValue = ownedStrings_.back().c_str();
            conVars_.push_back(std::make_unique<ConVar>(spec));
            var = conVars_.back().get();
            byName_.emplace(var->GetName(), var);
            registerOne(var);
        }
        static_cast<IConVar*>(var)->SetValue(value.c_str());
    }
}

}   // namespace g64ms
