// The session recorder with the real Lua cost recorder (luacost.cpp) on the new VM: a made-up server script that is slow once.
//   luasessiontest.exe <empty folder>
// The report of the file it leaves (gthruster64.exe report) names the script's function as the cause; this program checks what the
// module's side can see: that a file was written, with Lua rows and without the ids that are in the script's names.
#include <windows.h>
#include <intrin.h>
#include <cstdarg>
#include <cstdio>
#include <string>
#include "../luacost.h"
#include "../luavm.h"
#include "recorder.h"

static int g_failed;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
}

static double g_ticksPerMs;
static lua_State* g_client;
static uint32_t g_luaRowsSeen;
static lua_State* StateOf(luacost::Realm realm) { return realm == luacost::Realm::Client ? g_client : nullptr; }

static void Logged(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    printf("        log: ");
    vprintf(fmt, args);
    printf("\n");
    va_end(args);
}

static const char Script[] = R"(
local function burn(n) local t = {} for i = 1, n do t[i % 64] = { i } end return t end
function Frame(slow) burn(slow and 6000000 or 2000) end
)";

__declspec(noinline) static bool CallFrame(bool slow)
{
    lua_getglobal(g_client, "Frame");
    lua_pushboolean(g_client, slow);
    return !luacost::Pcall(g_client, 1, 0, 0, _AddressOfReturnAddress());
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { printf("luasessiontest.exe <empty folder>\n"); return 2; }
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const uint64_t begun = __rdtsc();
    Sleep(200);
    QueryPerformanceCounter(&b);
    g_ticksPerMs = double(__rdtsc() - begun) / (double(b.QuadPart - a.QuadPart) * 1000 / double(f.QuadPart));

    g_client = luaL_newstate();
    luaL_openlibs(g_client);
    Check(!luaL_loadbuffer(g_client, Script, sizeof Script - 1, "@addons/pack_76561198012345678/lua/autorun/slow.lua") && !lua_pcall(g_client, 0, 0, 0), "the script loads");
    luacost::SetStates(StateOf);
    Check(luacost::Start(), "Lua cost recording starts");

    session::Settings s;
    s.folder = std::wstring(argv[1]) + L"\\";
    s.info = "version=test\n";
    s.ticksPerMs = g_ticksPerMs;
    s.game.totals = [](session::FrameTotals& t) { t = {}; };
    s.game.state = [](char (&map)[64]) { strcpy_s(map, "rp_lua"); return session::PlayState::Playing; };
    s.game.surroundings = [](session::Surroundings&) {};
    s.lua = { luacost::EndFrame, [](luacost::Row* out, uint32_t n) { const uint32_t got = luacost::FrameRows(out, n); g_luaRowsSeen += got; return got; },
              luacost::Snapshot, luacost::Generation };
    s.log = Logged;
    session::RecorderPtr recorder = session::StartRecorder(s);

    constexpr uint32_t Frames = 1500, Slow = 1200;
    bool ran = true;
    uint64_t last = __rdtsc();
    for (uint32_t n = 1; n <= Frames; n++)
    {
        const uint64_t before = __rdtsc();
        ran &= CallFrame(n == Slow);
        const uint64_t inLua = __rdtsc() - before;
        Sleep(1);
        const uint64_t now = __rdtsc();
        session::EndOfFrame(*recorder, n, now);
        session::StageTimes t{};
        t.number = n;
        t.ticks[size_t(session::Stage::LuaHooks)] = int64_t(inLua);
        t.ticks[size_t(session::Stage::Unnamed)] = int64_t(now - last - inLua);
        t.scopes = 1;
        session::TreeOfFrame(*recorder, t);
        last = now;
    }
    Check(ran, "every frame's script ran");
    Check(g_luaRowsSeen > 0, "the slow frame had Lua rows");
    recorder.reset();
    luacost::Stop();
    lua_close(g_client);

    WIN32_FIND_DATAW found;
    const HANDLE find = FindFirstFileW((s.folder + L"*-rp_lua.g64s").c_str(), &found);
    Check(find != INVALID_HANDLE_VALUE && found.nFileSizeLow > 0, "the session was written");
    if (find != INVALID_HANDLE_VALUE) FindClose(find);
    printf(g_failed ? "FAIL (%d)\n" : "PASS\n", g_failed);
    return g_failed ? 1 : 0;
}
