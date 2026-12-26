// Which part of the engine a profiler scope belongs to: the stages a frame's time is split into (docs: session recording).
//
// A scope's own time (without the scopes inside it) counts for its stage. A scope whose name is not in the table belongs to the
// stage of the scope around it, so the stages always add up to the frame. Unnamed is what is left: time of the game thread that
// no scope names.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace session
{
enum class Stage : uint8_t
{
    Unnamed, RenderWait, Limiter, Network, Server, LuaHooks, LuaPanels, Input, Entities, Bones, ViewSetup, World, Props, Models,
    Translucents, Particles, Shadows, VguiPaint, VguiThink, Sound, Materials, FrameEnd, Files,
    Count
};
constexpr size_t StageCount = size_t(Stage::Count);

// In the session file and the report.
inline const char* NameOf(Stage s)
{
    static const char* const names[StageCount] = { "unnamed", "wait_render", "wait_limiter", "network", "server", "lua_hooks", "lua_panels", "input", "entities",
        "bones", "view_setup", "world", "props", "models", "translucents", "particles", "shadows", "vgui_paint", "vgui_think", "sound", "materials",
        "frame_end", "files" };
    return names[size_t(s)];
}

// Scopes whose calls are counted, as numbers of a frame.
enum class Counted : uint8_t { None, LuaCalls, ModelsDrawn, PropDraws, ParticleDraws, BoneSetups, Count };
constexpr size_t CountedCount = size_t(Counted::Count);

// The scopes this recorder opens itself (vprofrec::OwnEnter): they have no counterpart in the engine.
inline constexpr char ScopeRenderWait[] = "wait for the render thread";
inline constexpr char ScopeLimiter[] = "frame limiter";
inline constexpr char ScopeFrameStart[] = "engine's start of a frame";
inline constexpr char ScopeFrameJobs[] = "wait for the frame's jobs";
inline constexpr char ScopeBetweenFrames[] = "between two frames (window messages)";
inline constexpr char ScopeBeginFrame[] = "material system: begin of a frame";
inline constexpr char ScopeEndFrame[] = "material system: end of a frame";
inline constexpr char ScopeSwap[] = "material system: hand over to the render thread";
inline constexpr char ScopeEntityUpdates[] = "entity updates";
inline constexpr char ScopeLuaCall[] = "Lua call";           // one the engine has no scope of its own around

struct ScopeKind
{
    Stage stage;
    Counted counted;
};

namespace detail
{
struct Pattern
{
    const char* text;       // the whole name, or with a closing '*' its beginning
    Stage stage;
    Counted counted = Counted::None;
};
// The first that fits counts. Names: the engine's and the client's VPROF scopes in the Dec 2026 build.
inline constexpr Pattern Patterns[] = {
    { ScopeRenderWait, Stage::RenderWait },
    { ScopeLimiter, Stage::Limiter },
    { "Mat_ThreadedEndframe", Stage::RenderWait },
    { ScopeFrameStart, Stage::FrameEnd },
    { ScopeFrameJobs, Stage::FrameEnd },
    { ScopeBetweenFrames, Stage::FrameEnd },
    { ScopeBeginFrame, Stage::FrameEnd },
    { ScopeEndFrame, Stage::FrameEnd },
    { ScopeSwap, Stage::FrameEnd },
    { ScopeEntityUpdates, Stage::Network },

    { "CLuaInterface::CallFunctionProtected", Stage::LuaHooks, Counted::LuaCalls },
    { ScopeLuaCall, Stage::LuaHooks, Counted::LuaCalls },
    { "CLuaInterface::*", Stage::LuaHooks },
    { "CLuaGamemode::*", Stage::LuaHooks },
    { "Timer::Cycle", Stage::LuaHooks },

    { "_Host_RunFrame_Server*", Stage::Server },
    { "CBaseServer::*", Stage::Server },
    { "CGameServer::*", Stage::Server },
    { "SV_*", Stage::Server },
    { "CServerGame*", Stage::Server },
    { "PackEntities*", Stage::Server },

    { "NET_*", Stage::Network },
    { "CL_ReadPackets*", Stage::Network },
    { "CL_ProcessPacketEntities*", Stage::Network },
    { "CNetChan::*", Stage::Network },
    { "CClientState::*", Stage::Network },
    { "SendClientMessages", Stage::Network },
    { "CL_Move", Stage::Network },

    { "_Host_RunFrame_Input", Stage::Input },
    { "CInput::*", Stage::Input },
    { "_Host_RunFrame_Sound", Stage::Sound },
    { "S_*", Stage::Sound },
    { "CSoundEmitterSystem*", Stage::Sound },

    { "C_BaseAnimating::SetupBones*", Stage::Bones, Counted::BoneSetups },
    { "C_BaseAnimating::BuildTransformations", Stage::Bones },
    { "C_BaseAnimating::ThreadedBoneSetup", Stage::Bones },
    { "CBoneSetup*", Stage::Bones },
    { "Studio_*", Stage::Bones },

    { "Client SimulateEntities", Stage::Entities },
    { "Client TempEnts", Stage::Entities },
    { "UpdateClientSideAnimations", Stage::Entities },
    { "C_BaseEntity::Interpolate*", Stage::Entities },
    { "C_BaseEntity::*Simulat*", Stage::Entities },
    { "CPrediction::*", Stage::Entities },
    { "C_BasePlayer::*", Stage::Entities },
    { "PhysFrame*", Stage::Entities },
    { "CPhysics*", Stage::Entities },
    { "C_RopeKeyframe::ClientThink", Stage::Entities },

    { "ParticleMgr()->*", Stage::Particles },
    { "CParticle*", Stage::Particles, Counted::None },
    { "CNewParticleEffect::DrawModel", Stage::Particles, Counted::ParticleDraws },
    { "CNewParticleEffect::*", Stage::Particles },

    { "CShadow*", Stage::Shadows },
    { "CClientShadow*", Stage::Shadows },
    { "R_*Shadow*", Stage::Shadows },

    { "CStaticPropMgr::*", Stage::Props },
    { "CStaticProp::DrawModel*", Stage::Props, Counted::PropDraws },
    { "CStaticProp::*", Stage::Props },
    { "C_BaseAnimating::DrawModel", Stage::Models, Counted::ModelsDrawn },
    { "C_BaseAnimating::*Draw*", Stage::Models },
    { "CModelRender*", Stage::Models },
    { "DrawModelExecute*", Stage::Models },
    { "LightcacheGet*", Stage::Models },
    { "DrawOpaqueRenderables*", Stage::Models },
    { "DrawTranslucent*", Stage::Translucents },
    { "CRopeManager::*", Stage::Translucents },
    { "C_RopeKeyframe::*", Stage::Translucents },
    { "CSprite*", Stage::Translucents },

    { "MaterialProxy*", Stage::Materials },
    { "CMaterial::*", Stage::Materials },
    { "CMaterialSystem::EndFrame", Stage::FrameEnd },
    { "CMaterialSystem::SwapBuffers", Stage::FrameEnd },
    { "CheckUpdatingSteamResources", Stage::FrameEnd },
    { "CMaterialSystem::*", Stage::Materials },

    { "DrawWorld*", Stage::World },
    { "Shader_Draw*", Stage::World },
    { "EndUpdateLightmaps", Stage::World },
    { "R_RenderDynamicLightmaps", Stage::World },
    { "R_DrawBrushModel*", Stage::World },
    { "C_BaseEntity::DrawBrushModel", Stage::World },
    { "CViewRender::*", Stage::ViewSetup },
    { "BuildWorldRenderLists*", Stage::ViewSetup },
    { "BuildRenderable*", Stage::ViewSetup },
    { "CClientLeafSystem::*", Stage::ViewSetup },
    { "R_*", Stage::ViewSetup },

    { "CEngineVGui::Paint*", Stage::VguiPaint },
    { "VGui_DrawHud*", Stage::VguiPaint },
    { "CEngineVGui::*", Stage::VguiThink },
    { "vgui*", Stage::VguiThink },

    { "CBaseFileSystem::*", Stage::Files },
    { "CFileSystem*", Stage::Files },

    // around everything: what is left here is time without a name
    { "CEngine::Frame", Stage::Unnamed },
    { "_Host_RunFrame*", Stage::Unnamed },
    { "Host_RunFrame*", Stage::Unnamed },
};

// '*' stands for any run of characters.
inline bool Fits(const char* text, const char* name)
{
    for (; *text; text++, name++)
    {
        if (*text == '*')
        {
            if (!text[1]) return true;
            for (; *name; name++) if (Fits(text + 1, name)) return true;
            return false;
        }
        if (*text != *name) return false;
    }
    return !*name;
}
}

// The stage of the scope `name` inside a scope of stage `around`.
inline ScopeKind KindOf(const char* name, Stage around)
{
    ScopeKind found{ around, Counted::None };
    for (const detail::Pattern& p : detail::Patterns)
        if (detail::Fits(p.text, name)) { found = { p.stage, p.counted }; break; }
    // everything a listen server does is the server's, but for waits; Lua called by a panel is the panel's Lua
    if (around == Stage::Server && found.stage != Stage::RenderWait) found.stage = Stage::Server;
    if (found.stage == Stage::LuaHooks && (around == Stage::VguiPaint || around == Stage::VguiThink || around == Stage::LuaPanels)) found.stage = Stage::LuaPanels;
    return found;
}
}
