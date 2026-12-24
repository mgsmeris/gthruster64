// The translucency of an entity (translucency_proxies): engine.dll's Mod_RecomputeTranslucency (122420) binds every material of a
// studio model, and the binds serve only to run the materials' proxies, after which the material is asked whether it is translucent.
// With our material system each bind also copies the variables a proxy changed and records a command for the render thread. The one
// call of the loop (122534) runs the proxies alone now; a material whose shader state is still to be made is bound as before.
//
// Needs our material system: the game's own keeps its bind.
#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "engine/patch.h"

namespace translucency
{
// engine.dll, Dec 2026 build
inline constexpr enginepatch::FunctionSite Recompute = { 0x122420, 0x20A, 0x0C8B5015DFDB3E44ull };
constexpr size_t BindCall = 0x122526;       // to 122537: rbx the render context, [rsp+rdi*8+30h] the material, r14 the renderable
constexpr size_t BindCallSize = 17;
constexpr size_t MaterialSystem = 0xDBD188; // the engine's IMaterialSystem*
constexpr size_t ContextBind = 7;           // IMatRenderContext::Bind

using RunProxiesFn = bool (*)(void* material, void* proxyData);
inline RunProxiesFn g_runProxies;
inline unsigned char g_original[BindCallSize], g_written[BindCallSize];

inline const char* Check(const unsigned char* en)
{
    return enginepatch::MatchesBuild(en, Recompute) ? nullptr : "Mod_RecomputeTranslucency differs from the known build (or is already rewritten)";
}

// The proxies of our material system's materials, null when the game runs with its own.
inline RunProxiesFn ProxiesOf(void* materialSystem)
{
    HMODULE renderer = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, *static_cast<LPCWSTR*>(materialSystem), &renderer);
    return renderer ? reinterpret_cast<RunProxiesFn>(reinterpret_cast<void*>(GetProcAddress(renderer, "G64RenderRunProxies"))) : nullptr;
}

inline void BindForProxies(void* context, void* material, void* renderable)
{
    if (g_runProxies(material, renderable)) return;
    using Bind = void (*)(void*, void*, void*);
    reinterpret_cast<Bind>((*static_cast<void***>(context))[ContextBind])(context, material, renderable);
}

// Game thread, between frames, after Check. stub: enginepatch::AbsoluteJumpSize bytes near the engine. False when the page could not be
// unprotected.
inline bool Hook(unsigned char* en, unsigned char* stub, RunProxiesFn runProxies)
{
    static constexpr unsigned char Arguments[] = { 0x48, 0x89, 0xD9,                    // mov rcx,rbx
                                                   0x48, 0x8B, 0x54, 0xFC, 0x30,        // mov rdx,[rsp+rdi*8+30h]
                                                   0x4D, 0x89, 0xF0 };                  // mov r8,r14
    static_assert(sizeof Arguments + sizeof(enginepatch::Rel32Instruction) + 1 == BindCallSize);
    g_runProxies = runProxies;
    enginepatch::WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&BindForProxies));
    unsigned char* site = en + BindCall;
    const auto call = enginepatch::Rel32(0xE8, site + sizeof Arguments, stub);
    memcpy(g_written, Arguments, sizeof Arguments);
    memcpy(g_written + sizeof Arguments, call.bytes, sizeof call.bytes);
    g_written[BindCallSize - 1] = 0x90;                                                 // nop
    memcpy(g_original, site, BindCallSize);
    return enginepatch::WriteCode(site, g_written, BindCallSize);
}

// nullptr when the engine's code is back.
inline const char* Unhook(unsigned char* en)
{
    return enginepatch::RestoreWhy(enginepatch::RestoreCode(en + BindCall, g_written, g_original, BindCallSize), "another module has patched Mod_RecomputeTranslucency");
}
}
