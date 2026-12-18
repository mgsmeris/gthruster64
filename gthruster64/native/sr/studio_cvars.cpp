#include "studio_cvars.h"

namespace sr {

namespace {

constexpr char kQueueModeName[] = "studio_queue_mode";
constexpr char kHardwareMorphName[] = "r_hwmorph";
constexpr char kDefaultOn[] = "1";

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

}   // namespace

StudioCvars::StudioCvars() : queueMode_(queueModeSpec()), hardwareMorph_(hardwareMorphSpec()) {}

void StudioCvars::registerWith(g64sdk::ICvar* cvar) {
    if (cvar_ || !cvar) return;
    cvar_ = cvar;
    g64sdk::ConVar::setCvar(cvar);
    g64sdk::ConCommandBase::setDllIdentifier(cvar->AllocateDLLIdentifier());
    cvar->RegisterConCommand(&queueMode_);
    cvar->RegisterConCommand(&hardwareMorph_);
}

void StudioCvars::unregisterAll() {
    if (!cvar_) return;
    cvar_->UnregisterConCommand(&queueMode_);
    cvar_->UnregisterConCommand(&hardwareMorph_);
    cvar_ = nullptr;
}

}   // namespace sr
