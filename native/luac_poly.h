// surface.DrawPoly (client C5480): reads a list of { x, y, u, v } tables and hands it to the surface.
//
// The shipped function makes a CLuaObject with a registry reference for every vertex and reads the
// four fields through AF250, about fifty virtual calls a vertex. The rewrite keeps the four key
// strings on the Lua stack and reads vertices and fields raw.
//
// A raw read is what the shipped lookup answers as long as the value is there or the table has no
// metatable. A missing value in a table with a metatable stops the read before anything Lua could
// notice has happened, and the shipped function runs from the start. It also runs for an argument
// that is no table, which raises the error.
//
// Two references are taken and given back by the shipped function: one to the list, one to the
// vertex. They leave the registry as it was if its free list has two entries. If not, the shipped
// function runs and grows the registry.
#pragma once
#include "luac_env.h"

namespace luac::poly
{
constexpr size_t RvaDraw = 0xC5480, RvaDrawLen = 0x207;
constexpr size_t RvaVertices = 0x9037B0;      // the shipped function's own array, reused
constexpr size_t RvaSurface = 0xA8DE70;       // vgui's ISurface
constexpr size_t RvaScopeName = 0x677980;     // "surface.DrawPoly"
constexpr size_t SlotDrawPolygon = 0x338;     // ISurface::DrawTexturedPolygon(count, vertices, clip)
constexpr int MostVertices = 0xFFF;

struct Vertex { float x, y, u, v; };
static_assert(sizeof(Vertex) == 0x10);
constexpr const char* FieldKeys[] = { "x", "y", "u", "v" };   // in the order of Vertex
constexpr int Fields = 4;

using DrawPolygonFn = void (*)(void* surface, int count, const Vertex* vertices, bool clip);
inline entsgetall::LuaFn g_origDraw;

// The engine profiler's scope of the shipped function, while the profiler runs.
class ProfileScope
{
public:
    ProfileScope() : m_on(At<int>(Profile(), 0x100C) != 0)
    {
        if (m_on)
            reinterpret_cast<void (*)(void*, const char*, int, const char*, bool, int)>(At<void*>(g_cl, entsgetall::RvaVprofEnter))(
                Profile(), reinterpret_cast<const char*>(g_cl + RvaScopeName), 0, reinterpret_cast<const char*>(g_cl + entsgetall::RvaBudget), false, 4);
    }
    ~ProfileScope()
    {
        if (m_on) reinterpret_cast<void (*)(void*)>(At<void*>(g_cl, entsgetall::RvaVprofExit))(Profile());
    }
    ProfileScope(const ProfileScope&) = delete;
    ProfileScope& operator=(const ProfileScope&) = delete;

private:
    static void* Profile() { return At<void*>(g_cl, entsgetall::RvaVprof); }
    const bool m_on;
};

inline bool HasMetatable(lua_State* L, int index)
{
    if (!api.getmetatable(L, index)) return false;
    api.settop(L, -2);
    return true;
}

// The vertex table is on top, the four keys below it. False when a metamethod could answer for a missing field.
inline bool ReadVertex(lua_State* L, Vertex& vertex)
{
    float values[Fields];
    bool missing = false;
    for (int i = 0; i < Fields; i++)
    {
        api.pushvalue(L, -1 - Fields);   // the values pushed so far move the next key to the same place
        api.rawget(L, -2 - i);
        const int type = api.type(L, -1);
        values[i] = type == LuaNumber ? static_cast<float>(api.tonumber(L, -1)) : 0.f;
        missing |= type == LuaNil;
    }
    api.settop(L, -1 - Fields);
    if (missing && HasMetatable(L, -1)) return false;
    vertex = { values[0], values[1], values[2], values[3] };
    return true;
}

// Reads the list at index 1 up to its first entry that is no table. -1 when a metamethod could run.
inline int ReadVertices(lua_State* L, Vertex* vertices)
{
    for (const char* key : FieldKeys) api.pushstring(L, key);
    int count = 0;
    bool plain = true;
    while (count < MostVertices)
    {
        api.rawgeti(L, 1, count + 1);
        const int type = api.type(L, -1);
        const bool isVertex = type == LuaTable;
        if (isVertex) plain = ReadVertex(L, vertices[count]);
        api.settop(L, -2);
        if (type == LuaNil) plain = !HasMetatable(L, 1);
        if (!isVertex || !plain) break;
        count++;
    }
    api.settop(L, -1 - Fields);
    return plain ? count : -1;
}

inline int Draw(lua_State* L)
{
    char* iface = At<char*>(L, 0x78);
    if (!iface || iface != ClientLua() || api.type(L, 1) != LuaTable || !HasFreeReferences(L, 2)) return g_origDraw(L);
    State(iface) = L;
    auto vertices = reinterpret_cast<Vertex*>(g_cl + RvaVertices);
    {
        const ProfileScope scope;
        if (const int count = ReadVertices(L, vertices); count >= 0)
        {
            void* surface = At<void*>(g_cl, RvaSurface);
            reinterpret_cast<DrawPolygonFn>(Slot(surface, SlotDrawPolygon))(surface, count, vertices, true);
            return 0;
        }
    }
    return g_origDraw(L);
}
}
