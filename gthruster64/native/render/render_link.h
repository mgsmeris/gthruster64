// How a module that calls into g64render.dll finds it. The modules (the thin fronts, gthruster64-ingame.dll) link g64render's import
// library with /DELAYLOAD:g64render.dll and compile render_link.cpp, which makes the delay-load helper load the DLL by its full path:
// the game's own search order would look in the game's folder, where it is not.
#pragma once

namespace g64render {

// Loads g64render.dll from the folders around the calling module (its own, bin\win64 below it, its parent) unless the process has it
// already. False when it cannot be found or loaded: the caller then must not use an export, as the delay-load helper would raise an
// exception. Never call it from DllMain (it loads a DLL). Thread safe.
bool LoadRenderDll();

}   // namespace g64render
