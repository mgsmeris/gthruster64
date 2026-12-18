// The two console variables stock studiorender.dll registers (found by the strings at 0x180091538 and 0x180091568 and the
// constructor calls at 0x180002DD0 and 0x180002D30), with the x64 object layout engine.dll reads (matsys/convar.h):
//
//   studio_queue_mode  default "1", no flags; its change callback (0x1800650C0) re-applies the material system's thread mode.
//                      1 queues the draws for the render thread, 0 draws in the caller. Here it picks the drawer's mode.
//   r_hwmorph          default "1", FCVAR_CHEAT. Stock turns hardware morphing off with 0 and morphs on the CPU instead.
//                      This DLL has one flex path, the GPU's, so the variable is registered for the console and the scripts
//                      that read it, and changes nothing.
#pragma once
#include "matsys/convar.h"

namespace sr {

class StudioCvars {
public:
    StudioCvars();
    StudioCvars(const StudioCvars&) = delete;
    StudioCvars& operator=(const StudioCvars&) = delete;
    ~StudioCvars() { unregisterAll(); }

    // Registers both variables with the engine's console; a second call does nothing until unregisterAll.
    void registerWith(g64ms::ICvar* cvar);
    void unregisterAll();

    const g64ms::ConVar& queueModeVariable() const { return queueMode_; }
    const g64ms::ConVar& hardwareMorphVariable() const { return hardwareMorph_; }
    bool queued() const { return queueMode_.getInt() != 0; }
    bool hardwareMorph() const { return hardwareMorph_.getInt() != 0; }

private:
    g64ms::ConVar queueMode_;
    g64ms::ConVar hardwareMorph_;
    g64ms::ICvar* cvar_ = nullptr;
};

}   // namespace sr
