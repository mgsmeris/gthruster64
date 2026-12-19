#include "studio_cvars.h"

namespace sr {

namespace {

constexpr char kQueueModeName[] = "studio_queue_mode";
constexpr char kHardwareMorphName[] = "r_hwmorph";
constexpr char kGlintProceduralName[] = "r_glint_procedural";
constexpr char kGlintAlwaysDrawName[] = "r_glint_alwaysdraw";
constexpr char kDefaultOn[] = "1";
constexpr char kDefaultOff[] = "0";

g64sdk::ConVar::Spec queueModeSpec() {
    g64sdk::ConVar::Spec spec{};
    spec.name = kQueueModeName;
    spec.defaultValue = kDefaultOn;
    return spec;
}

g64sdk::ConVar::Spec hardwareMorphSpec() {
    g64sdk::ConVar::Spec spec{};
    spec.name = kHardwareMorphName;
    spec.defaultValue = kDefaultOn;
    spec.flags = g64sdk::FCVAR_CHEAT;
    return spec;
}

g64sdk::ConVar::Spec switchOffSpec(const char* name) {
    g64sdk::ConVar::Spec spec{};
    spec.name = name;
    spec.defaultValue = kDefaultOff;
    return spec;
}

}   // namespace

StudioCvars::StudioCvars()
    : queueMode_(queueModeSpec()),
      hardwareMorph_(hardwareMorphSpec()),
      glintProcedural_(switchOffSpec(kGlintProceduralName)),
      glintAlwaysDraw_(switchOffSpec(kGlintAlwaysDrawName)) {}

void StudioCvars::registerWith(g64sdk::ICvar* cvar) {
    if (cvar_ || !cvar) return;
    cvar_ = cvar;
    g64sdk::ConVar::setCvar(cvar);
    g64sdk::ConCommandBase::setDllIdentifier(cvar->AllocateDLLIdentifier());
    cvar->RegisterConCommand(&queueMode_);
    cvar->RegisterConCommand(&hardwareMorph_);
    cvar->RegisterConCommand(&glintProcedural_);
    cvar->RegisterConCommand(&glintAlwaysDraw_);
}

void StudioCvars::unregisterAll() {
    if (!cvar_) return;
    cvar_->UnregisterConCommand(&queueMode_);
    cvar_->UnregisterConCommand(&hardwareMorph_);
    cvar_->UnregisterConCommand(&glintProcedural_);
    cvar_->UnregisterConCommand(&glintAlwaysDraw_);
    cvar_ = nullptr;
}

}   // namespace sr
