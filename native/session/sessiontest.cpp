// Offline test of the session recorder (session/recorder.h): the real recorder, fed by a made-up game with known frames.
//   sessiontest.exe <empty folder>
//   sessiontest.exe --stages <gthruster64-dll.log>     the last 30 s summary of a recorded game, split into stages
//  1. the ring between two threads under load: order, and every loss counted
//  2. names of scopes and the stages they stand for
//  3. ten seconds of known frames, read back from the file; the same file cut off at several places
//  4. a frame that really takes long: its stacks and scopes are in the file, and how often and how long its thread was stopped for them
//  5. privacy: an address, SteamIDs and the user's name, which are all in the test's data, are not in the file
//  6. the folder's limit, the log's rotation
//  7. what the recorder costs the game thread per frame
//  8. sources: one that is refused or empty is named with its reason, and the others go on without it
//  9. moments chosen at random are given the scope that was open then; code that is in no module does not have the modules listed again
// 10. the marker key: seen, and the message that carries it reaches the window unchanged
// 11. work that another thread's timer sets off is found in the stacks as often as it runs, not more often
// 12. no file can be made: the recorder says so, and nothing is asked of Lua any more
// 13. a stay of more than four hours goes on in a second file: both files say so, and its Lua rows begin with what was done since the first
// 14. the log's lines about generated frames: one per start, stop and reason, and a summary for each stay
// The file of step 3 stays in the folder as known.g64s for gthruster64.exe selftest-session.
#include <windows.h>
#include <array>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include "../logrotate.h"
#include "../vprofrec.h"
#include "file.h"
#include "frametree.h"
#include "generated_frames.h"
#include "markerkey.h"
#include "recorder.h"
#include "ring.h"
#include "sampler.h"

static int g_failed;
static void Check(bool ok, const char* what, const std::string& detail = "")
{
    printf("  %s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    g_failed += !ok;
}

static double TicksPerMs()
{
    static const double rate = []
    {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        const uint64_t t = __rdtsc();
        Sleep(200);
        QueryPerformanceCounter(&b);
        return double(__rdtsc() - t) / (double(b.QuadPart - a.QuadPart) * 1000 / double(f.QuadPart));
    }();
    return rate;
}

// ---- the made-up game

constexpr char SecretAddress[] = "203.0.113.77:27015", SecretId[] = "STEAM_0:1:12345678", SecretId64[] = "76561198012345678";
static struct Game
{
    session::FrameTotals totals{};
    session::PlayState state = session::PlayState::Menu;
    const char* map = "";
    uint32_t luaFrame = 0;
} g_game;

static void ReadTotals(session::FrameTotals& t) { t = g_game.totals; }
static session::PlayState ReadState(char (&map)[64]) { strcpy_s(map, g_game.map); return g_game.state; }
static void ReadSurroundings(session::Surroundings& s)
{
    strcpy_s(s.address, SecretAddress);
    s.tickRate = 66; s.pingMs = 41; s.players = 63; s.maxPlayers = 128; s.entities = 1500; s.npcs = 7; s.props = 900;
    s.place[0] = -3; s.place[1] = 12; s.place[2] = 1;
    s.luaHeapBytes = 300ull << 20;
}
static uint32_t LuaRows(luacost::Row* out, uint32_t capacity, uint64_t calls)
{
    static const std::string file = std::string("@addons/rp_") + SecretId64 + "/lua/autorun/hud.lua", timer = std::string("panel of ") + SecretId;
    const luacost::Row rows[] = {
        { "HUDPaint", "", 0, 1, luacost::Kind::Hook, luacost::Realm::Client, true, 0, 0, calls, calls * 900000, calls * 100000, 1200000, 0, 0 },
        { "", file.c_str(), 17, 2, luacost::Kind::Function, luacost::Realm::Client, false, 0, uint32_t(calls), 0, calls * 800000, calls * 700000, 0, calls * 200000, calls * 4096 },
        // its own time shrinks a little from second to second, as totals do when the clock's rate is measured anew
        { timer.c_str(), "", 3, 3, luacost::Kind::Panel, luacost::Realm::Client, true, 0, 0, calls, calls * 100000, 5000000 - calls * 100, 150000, 0, 0 } };
    const uint32_t n = (std::min)(capacity, uint32_t(std::size(rows)));
    std::copy_n(rows, n, out);
    return n;
}

static std::vector<std::string> g_logged;
static void Logged(const char* fmt, ...)
{
    char line[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    g_logged.push_back(line);
}

static session::Settings TestSettings(const std::wstring& folder)
{
    session::Settings s;
    s.folder = folder;
    s.info = "version=test\noption.session_recording=1\n";
    s.ticksPerMs = TicksPerMs();
    s.game = { ReadTotals, ReadState, ReadSurroundings };
    s.lua = { [] { g_game.luaFrame++; }, [](luacost::Row* out, uint32_t n) { return LuaRows(out, n, 1); },
              [](luacost::Row* out, uint32_t n, bool) { return LuaRows(out, n, g_game.luaFrame); }, [] { return 1u; } };
    s.log = Logged;
    return s;
}

static std::vector<G64PresentRecord> g_presents;
static SRWLOCK g_presentsLock = SRWLOCK_INIT;
static uint32_t TakePresents(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped)
{
    AcquireSRWLockExclusive(&g_presentsLock);
    const uint32_t n = uint32_t((std::min)(g_presents.size(), size_t(capacity)));
    std::copy_n(g_presents.begin(), n, out);
    g_presents.erase(g_presents.begin(), g_presents.begin() + n);
    ReleaseSRWLockExclusive(&g_presentsLock);
    *dropped = 0;
    return n;
}

// ---- reading a file back

struct ReadFile_
{
    size_t luaCells = 0; ptrdiff_t luaBelowZero = 0;
    uint32_t luaMostCalls = 0;                                          // of one row in one second
    std::map<int, int> blocks;                                          // of each type
    std::map<int, std::vector<std::string>> columns;                    // by table
    std::map<int, std::vector<std::vector<uint32_t>>> rows;
    std::string everything;                                             // all payloads, unpacked
    std::string texts;                                                  // the same without the tables' cells
    std::vector<session::SlowFrameHeader> slow;
    std::vector<session::GameThreadCells> gameThreads;
    struct SourceSeen { session::SourceState state; uint32_t came; std::string reason; };
    std::map<std::string, SourceSeen> sources;                          // the last block's
    struct MomentSeen { uint32_t time; uint8_t stage; uint32_t name, stack; };
    std::vector<MomentSeen> moments;
    bool ended = false;

    uint32_t Cell(int table, size_t row, const char* column) const
    {
        const auto& names = columns.at(table);
        return rows.at(table)[row][size_t(std::find(names.begin(), names.end(), column) - names.begin())];
    }
};
static std::string Contents(const std::wstring& path)
{
    std::string all;
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return all;
    all.resize(GetFileSize(f, nullptr));
    DWORD got = 0;
    ReadFile(f, all.data(), DWORD(all.size()), &got, nullptr);
    all.resize(got);
    CloseHandle(f);
    return all;
}
static ReadFile_ Parse(const std::string& file)
{
    ReadFile_ out;
    DECOMPRESSOR_HANDLE unpack = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF | COMPRESS_RAW, nullptr, &unpack)) return out;
    for (size_t at = sizeof(session::FileHeader); at + sizeof(session::BlockHeader) <= file.size();)
    {
        session::BlockHeader h;
        memcpy(&h, file.data() + at, sizeof h);
        at += sizeof h;
        if (h.magic != session::BlockMagic || at + h.stored > file.size() || session::Checksum(file.data() + at, h.stored) != h.checksum) break;
        std::string payload(file.data() + at, h.stored);
        at += h.stored;
        if (h.flags & session::FlagCompressed)
        {
            std::string plain(h.length, '\0');
            SIZE_T length = 0;
            if (!Decompress(unpack, payload.data(), payload.size(), plain.data(), plain.size(), &length) || length != plain.size()) break;
            payload = std::move(plain);
        }
        out.blocks[h.type]++;
        out.everything += payload;
        if (h.type != uint16_t(session::BlockType::Rows)) out.texts += payload;
        const auto* p = reinterpret_cast<const uint8_t*>(payload.data());
        if (h.type == uint16_t(session::BlockType::Columns))
        {
            uint16_t count;
            memcpy(&count, p + 1, 2);
            size_t c = 3;
            for (int i = 0; i < count; i++)
            {
                uint16_t length;
                memcpy(&length, p + c, 2);
                out.columns[p[0]].emplace_back(payload.substr(c + 2, length));
                c += size_t(2) + length + 1;
            }
        }
        else if (h.type == uint16_t(session::BlockType::Rows))
        {
            uint32_t rows;
            memcpy(&rows, p + 1, 4);
            const size_t columns = out.columns[p[0]].size(), first = out.rows[p[0]].size();
            out.rows[p[0]].resize(first + rows, std::vector<uint32_t>(columns));
            size_t c = 5;
            for (size_t column = 0; column < columns; column++)
                for (int shift = 0; shift < 32; shift += 8)
                    for (uint32_t r = 0; r < rows; r++) out.rows[p[0]][first + r][column] |= uint32_t(p[c++]) << shift;
        }
        else if (h.type == uint16_t(session::BlockType::LuaSecond))
            for (size_t c = 8; c + 32 <= payload.size(); c += 32)
            {
                uint32_t cells[8];     // the row's number first
                memcpy(cells, p + c, sizeof cells);
                out.luaCells++;
                out.luaBelowZero += std::count(cells + 1, cells + 8, UINT32_MAX);
                out.luaMostCalls = (std::max)(out.luaMostCalls, cells[1]);
            }
        else if (h.type == uint16_t(session::BlockType::SlowFrame))
        {
            session::SlowFrameHeader slow;
            memcpy(&slow, p, sizeof slow);
            out.slow.push_back(slow);
        }
        else if (h.type == uint16_t(session::BlockType::GameThread))
        {
            session::GameThreadCells cells;
            memcpy(&cells, p, sizeof cells);
            out.gameThreads.push_back(cells);
        }
        else if (h.type == uint16_t(session::BlockType::Sources))
        {
            size_t c = 5;
            const auto text = [&]
            {
                uint16_t length;
                memcpy(&length, p + c, 2);
                c += size_t(2) + length;
                return payload.substr(c - length, length);
            };
            for (int left = p[4]; left; left--)
            {
                const std::string name = text();
                text();
                ReadFile_::SourceSeen seen{ session::SourceState(p[c]), 0, "" };
                memcpy(&seen.came, p + c + 1, 4);
                c += 5;
                seen.reason = text();
                out.sources[name] = seen;
            }
        }
        else if (h.type == uint16_t(session::BlockType::Moments))
            for (size_t c = 0; c + 13 <= payload.size(); c += 13)
            {
                ReadFile_::MomentSeen m;
                memcpy(&m.time, p + c, 4); m.stage = p[c + 4]; memcpy(&m.name, p + c + 5, 4); memcpy(&m.stack, p + c + 9, 4);
                out.moments.push_back(m);
            }
        else if (h.type == uint16_t(session::BlockType::End)) out.ended = true;
    }
    CloseDecompressor(unpack);
    return out;
}
static std::vector<std::wstring> Sessions(const std::wstring& folder)
{
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW f;
    const HANDLE find = FindFirstFileW((folder + L"*.g64s").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return names;
    do names.push_back(f.cFileName); while (FindNextFileW(find, &f));
    FindClose(find);
    return names;
}

// ---- 1

static void TestRing()
{
    constexpr uint64_t Entries = 5000000;
    static session::Ring<std::array<uint64_t, 4>, 1024> ring;
    std::thread reader([]
    {
        uint64_t last = 0, seen = 0;
        bool whole = true;
        while (last < Entries)
        {
            const auto* e = ring.Front();
            if (!e) { std::this_thread::yield(); continue; }
            whole &= (*e)[0] > last && (*e)[1] == (*e)[0] * 3 && (*e)[3] == ~(*e)[0];
            last = (*e)[0];
            seen++;
            ring.Pop();
        }
        Check(whole, "ring: every entry whole and in order", std::to_string(seen) + " read");
        Check(seen + ring.Lost() >= Entries && seen <= Entries, "ring: what is not read was counted as lost", std::to_string(ring.Lost()) + " lost");
    });
    for (uint64_t i = 1; i <= Entries; i++)
        while (!ring.Push({ i, i * 3, 0, ~i })) if (i < Entries) break;     // the last one has to arrive
    reader.join();
}

// ---- 2

static void TestStages()
{
    using session::Stage;
    const struct { const char* name; Stage around, want; } cases[] = {
        { "CEngine::Frame", Stage::Unnamed, Stage::Unnamed }, { "CViewRender::Render", Stage::Unnamed, Stage::ViewSetup },
        { "DrawWorld", Stage::ViewSetup, Stage::World }, { "CLuaInterface::CallFunctionProtected", Stage::Unnamed, Stage::LuaHooks },
        { "CLuaInterface::CallFunctionProtected", Stage::VguiPaint, Stage::LuaPanels }, { "surface.DrawText", Stage::LuaPanels, Stage::LuaPanels },
        { "CEngineVGui::Paint", Stage::Unnamed, Stage::VguiPaint }, { "CEngineVGui::Simulate", Stage::Unnamed, Stage::VguiThink },
        { "C_BaseAnimating::SetupBones", Stage::Models, Stage::Bones }, { "PhysFrame", Stage::Server, Stage::Server },
        { "CShadowMgr::RenderShadows", Stage::ViewSetup, Stage::Shadows }, { session::ScopeRenderWait, Stage::VguiPaint, Stage::RenderWait },
        { "C_BaseEntity::InterpolateServerEntities", Stage::Unnamed, Stage::Entities }, { "never seen before", Stage::Sound, Stage::Sound } };
    std::string wrong;
    for (const auto& c : cases)
        if (session::KindOf(c.name, c.around).stage != c.want) wrong += std::string(" ") + c.name;
    Check(wrong.empty(), "scope names stand for their stages", wrong);
}

// A frame of nested scopes, entered as vprofrec's worker does, with a parent that was not used in the frame itself.
static void TestTree()
{
    vprofrec::Node root{}, view{}, world{}, hook{}, wait{}, old{}, inOld{};
    constexpr uint32_t Frame = 9;
    const vprofrec::Node* last = nullptr;
    const auto scope = [&](vprofrec::Node& n, vprofrec::Node& around, const char* name, uint64_t ticks, uint32_t calls, uint32_t frame)
    {
        n.name = n.text = name; n.parent = &around; n.ticks = ticks; n.calls = calls; n.frame = frame;
        session::ClassifyScope(name, around.stage, n.stage, n.counted);
        if (frame == Frame) { n.usedBefore = const_cast<vprofrec::Node*>(last); last = &n; }
    };
    root.frame = Frame;
    scope(view, root, "CViewRender::Render", 600, 1, Frame);
    scope(world, view, "DrawWorld", 200, 2, Frame);
    scope(hook, view, "CLuaInterface::CallFunctionProtected", 100, 7, Frame);
    scope(wait, root, session::ScopeRenderWait, 250, 1, Frame);
    scope(old, root, "_Host_RunFrame_Server", 5000, 1, Frame - 1);
    scope(inOld, old, "PhysFrame", 50, 3, Frame);
    const session::StageTimes t = session::StagesOf(Frame, 1000, last);
    const auto of = [&](session::Stage s) { return t.ticks[size_t(s)]; };
    int64_t sum = 0;
    for (int64_t ticks : t.ticks) sum += ticks;
    Check(of(session::Stage::ViewSetup) == 300 && of(session::Stage::World) == 200 && of(session::Stage::LuaHooks) == 100 && of(session::Stage::RenderWait) == 250 &&
          of(session::Stage::Server) == 50 && of(session::Stage::Unnamed) == 100 && sum == 1000 && t.scopes == 14 && t.counted[size_t(session::Counted::LuaCalls)] == 7,
          "a frame's scopes are split into stages that add up to it");
    static session::ScopeTime scopes[session::MaxScopesOfFrame];
    const size_t n = session::ScopesOf(Frame, 1000, last, scopes);
    Check(n == 5 && scopes[0].parent == -1 && scopes[1].parent == 0 && scopes[2].parent == 0 && scopes[3].parent == -1 && scopes[4].parent == -1, "its scopes come after the ones around them");
}

// ---- 3

constexpr uint32_t KnownFrames = 3000, KnownSlow = 1500;
constexpr double KnownMs = 4, KnownSlowMs = 40;

// Frames of 4 ms, one of 40 ms; the clock runs ahead of the real one, so this takes no ten seconds.
static void PlayKnownFrames(session::Recorder& r)
{
    const auto ticks = [](double ms) { return uint64_t(ms * TicksPerMs()); };
    uint64_t time = __rdtsc();
    session::EndOfFrame(r, 1, time);        // in the menu
    g_game.state = session::PlayState::Playing;
    g_game.map = "rp_test";
    for (uint32_t n = 2; n < 2 + KnownFrames; n++)
    {
        const double ms = n == KnownSlow ? KnownSlowMs : KnownMs;
        time += ticks(ms);
        g_game.totals.gcStep += ticks(0.5);
        g_game.totals.luaBytes += 100000;
        g_game.totals.netIn += 700;
        g_game.totals.entityPackets += n % 4 == 0;
        g_game.totals.entityUpdates += n % 4 == 0 ? 90 : 0;
        g_game.totals.queueFrames = n;
        g_game.totals.queueKnown = true;
        g_game.totals.renderThread = 1;
        if (n % 500 == 0) session::Mark(r);

        session::StageTimes t{};
        t.number = n;
        t.scopes = 900;
        const auto stage = [&](session::Stage s, double share) { t.ticks[size_t(s)] = int64_t(double(ticks(ms)) * share); };
        stage(session::Stage::LuaHooks, 0.5); stage(session::Stage::VguiPaint, 0.2); stage(session::Stage::RenderWait, 0.26); stage(session::Stage::Unnamed, 0.04);
        t.counted[size_t(session::Counted::LuaCalls)] = 400;
        session::TreeOfFrame(r, t);
        if (n == KnownSlow)
        {
            const session::ScopeTime scopes[] = { { "CEngine::Frame", -1, session::Stage::Unnamed, 1, ticks(39) },
                { "CLuaInterface::CallFunctionProtected", 0, session::Stage::LuaHooks, 400, ticks(20) }, { "surface.DrawText", 1, session::Stage::LuaHooks, 9, ticks(5) } };
            session::ScopesOfFrame(r, n, scopes, std::size(scopes));
        }
        G64PresentRecord p{};
        p.end = time; p.queueFrame = n - 1; p.present = n; p.gpuPresent = n - 2; p.gpuNs = 3700000;
        p.wallNs = uint32_t(ms * 1e6); p.gpuWaitNs = 1000000; p.drawNs = 2000000; p.draws = 1234; p.threaded = 1;
        p.generated = n % 2; p.generationGpuNs = p.generated * 1200000;
        AcquireSRWLockExclusive(&g_presentsLock);
        g_presents.push_back(p);
        ReleaseSRWLockExclusive(&g_presentsLock);
        session::EndOfFrame(r, n, time);
        // the worker has to have set its limits before the slow frame comes, and to write more than one block of rows
        constexpr uint32_t PauseEvery = 500;
        constexpr DWORD PauseMs = 700;
        if (n % PauseEvery == 0 && n != KnownSlow) Sleep(PauseMs);
        else if (n % 100 == 0) Sleep(1);
    }
}
static void TestKnownFrames(const std::wstring& folder)
{
    g_game = {};
    const session::RecorderPtr r = session::StartRecorder(TestSettings(folder));
    session::SetRenderer(*r, { TakePresents, nullptr });
    session::Refuse(*r, session::Source::GpuPasses, "the test's renderer has none");
    PlayKnownFrames(*r);
    Sleep(1500);        // the worker writes once a second
    const std::vector<std::wstring> files = Sessions(folder);
    Check(files.size() == 1 && files[0].find(L"-rp_test") != std::wstring::npos, "one file for the session, named by its map");
    if (files.size() != 1) return;
    const ReadFile_ running = Parse(Contents(folder + files[0]));
    Check(running.rows.count(1) && running.rows.at(1).size() == KnownFrames && !running.ended, "a game that dies now leaves every frame",
          std::to_string(running.rows.count(1) ? running.rows.at(1).size() : 0) + " frames");

    g_game.state = session::PlayState::Menu;    // disconnect
    g_game.map = "";
    session::EndOfFrame(*r, 2 + KnownFrames, __rdtsc() + uint64_t(3600000 * TicksPerMs()));
    session::StageTimes last{};
    last.number = 2 + KnownFrames;
    session::TreeOfFrame(*r, last);
    Sleep(400);
    Check(!session::Recording(*r), "the session ends with the game's return to the menu");

    const std::string file = Contents(folder + files[0]);
    const ReadFile_ f = Parse(file);
    const auto near_ = [](double a, double b) { return std::abs(a - b) <= b * 0.001 + 2; };
    constexpr size_t Row = 700;
    Check(f.ended && f.rows.at(1).size() == KnownFrames && f.rows.at(2).size() >= KnownFrames - 1, "all frames and presents are in the finished file");
    Check(near_(f.Cell(1, Row, "frame"), 40000) && near_(f.Cell(1, Row, "lua_hooks"), 20000) && near_(f.Cell(1, Row, "wait_render"), 10400) &&
          near_(f.Cell(1, Row, "gc_step"), 5000) && f.Cell(1, Row, "lua_bytes") == 100000 && f.Cell(1, Row, "net_in") == 700 && f.Cell(1, Row, "scopes") == 900,
          "a frame's cells are what the game said");
    Check(near_(f.Cell(2, Row, "wall"), 40000) && near_(f.Cell(2, Row, "gpu"), 37000) && f.Cell(2, Row, "draws") == 1234, "a present's cells too");
    Check(f.Cell(2, Row, "generated") + f.Cell(2, Row + 1, "generated") == 1 && f.Cell(2, Row, "generation_gpu") + f.Cell(2, Row + 1, "generation_gpu") == 12000,
          "and the picture generated after every other frame, with the graphics card's time for it");
    Check(f.Cell(3, 3, "players") == 63 && int32_t(f.Cell(3, 3, "x256")) == -3 && f.Cell(3, 3, "tick_rate") == 66, "the second's figures too");
    Check(f.slow.size() == 1 && f.slow[0].number == KnownSlow && f.slow[0].scopes == 3 && f.slow[0].luaRows == 3, "the one slow frame has its scopes and Lua rows",
          std::to_string(f.slow.size()) + " slow");
    Check(f.luaCells >= 3 && f.luaBelowZero == 0, "a Lua total that shrinks a little adds nothing", std::to_string(f.luaBelowZero) + " below zero of " + std::to_string(f.luaCells));
    Check(f.blocks.at(int(session::BlockType::LuaSecond)) >= 1 && f.blocks.at(int(session::BlockType::Event)) >= 7, "Lua seconds, markers and state changes");

    using session::SourceState;
    const auto source = [&](const char* name) { const auto at = f.sources.find(name); return at == f.sources.end() ? ReadFile_::SourceSeen{} : at->second; };
    Check(f.sources.size() == session::SourceCount && f.blocks.at(int(session::BlockType::Sources)) >= 3, "the sources are looked at when the session begins, later and at its end");
    Check(source("stages").state == SourceState::Working && source("stages").came == KnownFrames && source("presents").state == SourceState::Working &&
          source("gpu_time").state == SourceState::Working && source("lua_rows").state == SourceState::Working && source("network").state == SourceState::Working,
          "a source that worked says so, and how much came");
    Check(source("gpu_passes").state == SourceState::Refused && source("gpu_passes").reason == "the test's renderer has none" && source("wait_limiter").state == SourceState::Empty &&
          !source("wait_limiter").reason.empty() && source("stacks").state == SourceState::Refused, "a refused and an empty one say why");

    size_t before = 0;
    bool growing = true;
    for (double share : { 0.2, 0.5, 0.9 })
    {
        const ReadFile_ cut = Parse(file.substr(0, size_t(double(file.size()) * share)));
        const size_t rows = cut.rows.count(1) ? cut.rows.at(1).size() : 0;
        growing &= !cut.ended && rows >= before && rows <= KnownFrames;
        before = rows;
    }
    Check(growing, "cut off in the middle, the file reads up to there");

    char user[256] = "";
    GetEnvironmentVariableA("USERNAME", user, sizeof user);
    std::string found;
    for (const char* secret : { SecretAddress, "203.0.113", SecretId, SecretId64, static_cast<const char*>(user) })
        if (*secret && (f.everything.find(secret) != std::string::npos || file.find(secret) != std::string::npos)) found += std::string(" ") + secret;
    // not in the cells: the low bytes of consecutive frame numbers lie side by side and spell this one, too
    if (f.texts.find("12345678") != std::string::npos) found += " 12345678";
    Check(found.empty() && f.everything.find("hud.lua") != std::string::npos && f.everything.find("server=") != std::string::npos,
          "privacy: no address, no SteamID, no user name; the script's name and the address's hash are there", found);
    printf("        %zu KB for %u frames\n", file.size() / 1024, KnownFrames);
    CopyFileW((folder + files[0]).c_str(), (folder + L"known.g64s").c_str(), FALSE);
    DeleteFileW((folder + files[0]).c_str());
}

// ---- 4

static volatile uint64_t g_sink;
__declspec(noinline) static void SpinFor(double ms)
{
    const uint64_t end = __rdtsc() + uint64_t(ms * TicksPerMs());
    while (__rdtsc() < end) g_sink = g_sink * 31 + 1;
}
static uint64_t CyclesOfThisThread()
{
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    return cycles;
}
static int StackOfThread(void* thread, uint64_t* out, int, uint64_t* stoppedTicks)
{
    const uint64_t before = __rdtsc();
    if (SuspendThread(thread) == DWORD(-1)) return 0;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL;
    const bool got = GetThreadContext(thread, &c);
    ResumeThread(thread);
    *stoppedTicks = __rdtsc() - before;
    out[0] = c.Rip;
    return got ? 1 : 0;
}
static void TestSlowFrame(const std::wstring& folder)
{
    g_game = {};
    session::Settings s = TestSettings(folder);
    s.stackOf = StackOfThread;
    const session::RecorderPtr r = session::StartRecorder(s);
    g_game.state = session::PlayState::Playing;
    g_game.map = "gm_real";
    constexpr uint32_t Slow = 300;
    constexpr double AfterMs = 1100;        // frames go on for over a second after the slow one: a second's row has its stops
    uint64_t slowEnd = 0;
    double ownShare = 0;                    // of the slow frame the thread had a processor, by its own count
    for (uint32_t n = 1; !slowEnd || double(__rdtsc() - slowEnd) < AfterMs * TicksPerMs(); n++)
    {
        const uint64_t begun = __rdtsc(), ranBefore = CyclesOfThisThread();
        SpinFor(n == Slow ? 60 : 2);
        const uint64_t now = __rdtsc();
        if (n == Slow)
        {
            slowEnd = now;
            ownShare = double(CyclesOfThisThread() - ranBefore) / double(now - begun);
        }
        session::EndOfFrame(*r, n, now);
        session::StageTimes t{};
        t.number = n;
        session::TreeOfFrame(*r, t);
    }
    Sleep(1300);
    session::HurryUp(*r);
    Sleep(200);
    const auto files = Sessions(folder);
    ReadFile_ f;
    for (const std::wstring& name : files) if (name.find(L"gm_real") != std::wstring::npos) f = Parse(Contents(folder + name));
    const auto slow = std::find_if(f.slow.begin(), f.slow.end(), [](const auto& h) { return h.number == Slow; });
    Check(slow != f.slow.end() && slow->threads == 1, "a frame of 60 ms is found slow and has stacks", std::to_string(f.slow.size()) + " slow frames");
    Check(f.blocks[int(session::BlockType::Modules)] >= 1 && f.blocks[int(session::BlockType::Stacks)] >= 1, "its addresses can be named: the modules are listed");

    const auto game = std::find_if(f.gameThreads.begin(), f.gameThreads.end(), [](const auto& g) { return g.number == Slow; });
    char detail[200] = "none";
    if (game != f.gameThreads.end())
        snprintf(detail, sizeof detail, "%u stops, %.3f ms in all, %.3f ms the longest; it ran %.1f of %.1f ms, by its own count %.0f %% of the frame", game->stops,
                 game->stopped / 1e4, game->longest / 1e4, game->ran / 1e4, game->watched / 1e4, ownShare * 100);
    // The first stop lies before the time from the first stack to the last, and a stop for a moment may lie after it. The thread
    // spins all through the frame. Of that time it had a processor no less than it counted itself over the whole frame, less a
    // quarter: the two are not quite the same time, and a computer that is busy with other work takes the processor away in the one
    // more than in the other. And it ran no longer than the time that passed, a cycle of Windows' count being a tick of the clock
    // as the sampler takes it to be; the quarter there is for the two counts not being read at one moment.
    constexpr double ShareOff = 0.25;
    Check(game != f.gameThreads.end() && game->stops >= 2 && game->longest > 0 && game->longest <= game->stopped &&
          game->stopped <= game->watched + 2 * uint64_t(game->longest) && game->ran <= game->watched * (1 + ShareOff) && game->ran >= game->watched * (ownShare - ShareOff),
          "the slow frame says how often and how long its thread was stopped, and how much of the time it ran", detail);
    uint64_t stops = 0, stopped = 0, longest = 0;
    for (size_t row = 0; f.rows.count(3) && row < f.rows.at(3).size(); row++)
    {
        stops += f.Cell(3, row, "game_stops");
        stopped += f.Cell(3, row, "game_stopped");
        longest = (std::max)(longest, uint64_t(f.Cell(3, row, "game_longest_stop")));
    }
    snprintf(detail, sizeof detail, "%llu stops, %.3f ms in all, %.3f ms the longest", stops, double(stopped) / 1e4, double(longest) / 1e4);
    Check(game != f.gameThreads.end() && stops >= game->stops && stopped >= game->stopped && longest >= game->longest && longest <= stopped,
          "the seconds add up the stops of the session", detail);
}

// ---- 6

static void Make(const std::wstring& path, size_t bytes)
{
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    const std::string content(bytes, 'x');
    DWORD put;
    WriteFile(f, content.data(), DWORD(bytes), &put, nullptr);
    CloseHandle(f);
}
static bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
static void TestFolderAndLogs(const std::wstring& folder)
{
    const std::wstring own = folder + L"limit\\";
    CreateDirectoryW(own.c_str(), nullptr);
    for (const wchar_t* name : { L"20260101-000000-a", L"20260102-000000-b", L"20260103-000000-c" }) { Make(own + name + L".g64s", 1000); Make(own + name + L".html", 500); }
    Make(own + L"salt.bin", 16);
    session::LimitFolder(own, 3200);
    Check(!Exists(own + L"20260101-000000-a.g64s") && !Exists(own + L"20260101-000000-a.html") && Exists(own + L"20260102-000000-b.g64s") &&
          Exists(own + L"20260103-000000-c.html") && Exists(own + L"salt.bin"), "over its limit the folder loses the oldest session and its report, nothing else");

    const std::wstring log = own + L"gthruster64-dll.log";
    for (size_t start = 1; start <= 13; start++) { logrotate::Rotate(log); Make(log, start); }
    Check(Contents(log).size() == 13 && Contents(logrotate::Older(log, 1)).size() == 12 && Contents(logrotate::Older(log, 9)).size() == 4 &&
          !Exists(logrotate::Older(log, 10)), "after 13 starts there are ten logs, the newest first");
}

// ---- 8

// The profiler, the renderer and Lua give nothing: what is left is recorded, with the waits measured apart and the rest unnamed.
static void TestMissingSources(const std::wstring& folder)
{
    g_game = {};
    session::Settings s = TestSettings(folder);
    s.lua = {};
    const session::RecorderPtr r = session::StartRecorder(s);
    session::Refuse(*r, session::Source::Stages, "tier0 is another one");
    session::Refuse(*r, session::Source::LuaRows, "no new VM");
    session::Refuse(*r, session::Source::Presents, "another renderer");
    g_game.state = session::PlayState::Playing;
    g_game.map = "gm_missing";
    g_game.totals.queueKnown = g_game.totals.limiterKnown = true;
    constexpr uint32_t Frames = 200;
    const auto ticks = [](double ms) { return uint64_t(ms * TicksPerMs()); };
    uint64_t time = __rdtsc() - ticks(Frames * 10 + 1000);      // long over: nobody waits for their stages
    for (uint32_t n = 1; n <= Frames; n++)
    {
        time += ticks(10);
        g_game.totals.waitedForRender += ticks(3);
        g_game.totals.waitedForLimiter += ticks(2);
        g_game.totals.netIn += 500;
        session::EndOfFrame(*r, n, time);
    }
    Sleep(1300);
    ReadFile_ f;
    for (const std::wstring& name : Sessions(folder)) if (name.find(L"gm_missing") != std::wstring::npos) f = Parse(Contents(folder + name));
    constexpr uint32_t Flags = session::frame::NoStages | session::frame::WaitsKnown | session::frame::LimiterSeen;
    const bool there = f.rows.count(1) && f.rows.at(1).size() == Frames - 1;
    Check(there && (f.Cell(1, 50, "flags") & Flags) == Flags && std::abs(int(f.Cell(1, 50, "wait_render")) - 30000) < 5 && std::abs(int(f.Cell(1, 50, "wait_limiter")) - 20000) < 5 &&
          std::abs(int(f.Cell(1, 50, "unnamed")) - 50000) < 5 && f.Cell(1, 50, "net_in") == 500, "without the profiler, the renderer and Lua the rest is recorded all the same");
    bool told = false;
    for (const std::string& line : g_logged) told |= line.find("source stages of the frame (engine profiler): refused: tier0 is another one") != std::string::npos;
    Check(told, "the log says which source is missing and why");
}

// ---- 9

static session::Recorder* g_asked;
static void TestMoments(const std::wstring& folder)
{
    g_game = {};
    session::Settings s = TestSettings(folder);
    // beside the thread's own place an address in memory that is nobody's module, another one every time, as code made at run time has
    s.stackOf = [](void* thread, uint64_t* out, int capacity, uint64_t* stoppedTicks)
    {
        static const auto made = reinterpret_cast<uint64_t>(VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT, PAGE_READWRITE));
        static uint64_t next = 0;
        if (!StackOfThread(thread, out, capacity, stoppedTicks)) return 0;
        out[1] = made + next++ % (1 << 20);
        return 2;
    };
    const session::RecorderPtr r = session::StartRecorder(s);
    g_asked = r.get();
    g_game.state = session::PlayState::Playing;
    g_game.map = "gm_moments";

    // the profiler's notes and its worker, without tier0 around them
    using namespace vprofrec;
    g_observer = { session::ClassifyScope, [](uint32_t number, uint64_t ticks, const Node* last) { session::TreeOfFrame(*g_asked, session::StagesOf(number, ticks, last)); }, nullptr,
                   [] { return session::NextMoment(*g_asked); },
                   [](uint64_t moment, const Node* open) { const auto scope = session::OpenScopeOf(open); session::ScopeAt(*g_asked, moment, scope.name, scope.stage); } };
    Check(!StartWorker(TicksPerMs()), "the profiler's worker starts without tier0");
    g_w.own = 1;

    constexpr uint32_t Frames = 1750;               // seven seconds: the modules could be listed a second time after five
    for (uint32_t n = 1; n <= Frames + 1; n++)      // of 4 ms: a quarter in the sound's scope, a quarter in a Lua call, a half without one
    {
        if (n > Frames) g_game.state = session::PlayState::Menu;        // the session ends with the last frame
        OwnEnter("_Host_RunFrame_Sound"); SpinFor(1); OwnExit();
        SpinFor(2);
        OwnEnter(session::ScopeLuaCall); SpinFor(1); OwnExit();
        const uint64_t now = __rdtsc();
        g_w.ring[g_w.at++ & (RingSize - 1)] = now | WordFrame;
        Publish();
        session::EndOfFrame(*r, n, now);
    }
    Sleep(1800);
    StopWorker();
    g_observer = {};

    ReadFile_ f;
    for (const std::wstring& name : Sessions(folder)) if (name.find(L"gm_moments") != std::wstring::npos) f = Parse(Contents(folder + name));
    std::map<uint8_t, int> of;
    for (const auto& m : f.moments) of[m.stage]++;
    const int all = int(f.moments.size()), sound = of[uint8_t(session::Stage::Sound)], lua = of[uint8_t(session::Stage::LuaHooks)], unnamed = of[uint8_t(session::Stage::Unnamed)];
    char detail[120];
    snprintf(detail, sizeof detail, "%d moments: sound %d, Lua %d, unnamed %d, not known %d", all, sound, lua, unnamed, of[session::UnknownStage]);
    // one the session's end came upon; and on a computer that is busy with other work the profiler's worker is late for one now and then
    const int unknownAtMost = 1 + all / 20;
    // of so few the shares are off by up to four times the root of their number
    const auto fits = [&](int got, double share) { return std::abs(got - share * all) <= 4 * std::sqrt(all * share * (1 - share)) + 1; };
    Check(all >= 40 && fits(sound, 0.25) && fits(lua, 0.25) && fits(unnamed, 0.5) && of[session::UnknownStage] <= unknownAtMost, "moments fall into the scopes by the scopes' time", detail);
    Check(f.sources["stacks"].state == session::SourceState::Working, "their stacks could be taken");
    Check(f.blocks[int(session::BlockType::Modules)] == 1, "addresses in no module do not have the modules listed again", std::to_string(f.blocks[int(session::BlockType::Modules)]) + " lists");
}

// ---- 10

static int g_marks;
static bool g_recording;
static void TestMarkerKey()
{
    // Windows calls the hook for real input only, not for posted messages: the test calls it as Windows does
    constexpr LPARAM Repeat = 1, Scan = LPARAM(0x43) << 16, Held = LPARAM(1) << 30, Up = LPARAM(3) << 30;
    const auto press = [&]
    {
        LRESULT kept = 0;
        for (const auto& [code, key, state] : { std::tuple<int, WPARAM, LPARAM>{ HC_NOREMOVE, VK_F9, Repeat | Scan }, { HC_ACTION, VK_F9, Repeat | Scan }, { HC_ACTION, VK_F9, Repeat | Scan | Held },
                                                { HC_ACTION, VK_F9, Repeat | Scan | Up }, { HC_ACTION, 'W', Repeat } })
            kept |= session::MarkerKey::OnKey(code, key, state);
        return kept;
    };
    const bool installed = session::MarkerKey::Install([] { return g_recording; }, [] { g_marks++; });
    LRESULT kept = press();
    const int marksIdle = g_marks;
    g_recording = true;
    kept |= press();
    session::MarkerKey::Remove();
    Check(installed && !marksIdle && g_marks == 1, "F9 marks once per press, and only while a session is recorded", std::to_string(g_marks) + " marks");
    Check(!kept, "no key message is kept from the game");
}

// ---- 7

static void TestCost(const std::wstring& folder)
{
    g_game = {};
    const session::RecorderPtr r = session::StartRecorder(TestSettings(folder));
    g_game.state = session::PlayState::Playing;
    g_game.map = "gm_cost";
    constexpr uint32_t Frames = 20000;
    constexpr double FrameMs = 3;               // of a fast game: the smaller the frame, the larger the share
    uint64_t time = __rdtsc(), spent = 0, worst = 0;
    for (uint32_t n = 1; n <= Frames; n++)
    {
        time += uint64_t(FrameMs * TicksPerMs());
        session::StageTimes t{};
        t.number = n;
        session::TreeOfFrame(*r, t);
        const uint64_t before = __rdtsc();
        session::EndOfFrame(*r, n, time);
        const uint64_t took = __rdtsc() - before;
        spent += took;
        worst = (std::max)(worst, took);
        if (n % 100 == 0) Sleep(1);
    }
    // the profiler's notes, the larger part: the code of vprofrec::Enter and Exit without the engine around it
    constexpr int Scopes = 1000000;
    vprofrec::StartWorker(TicksPerMs());
    vprofrec::g_w.own = 1;
    const uint64_t begun = __rdtsc();
    for (int i = 0; i < Scopes; i++) { vprofrec::OwnEnter("scope"); vprofrec::OwnExit(); }
    const double scopeNs = double(__rdtsc() - begun) / TicksPerMs() * 1e6 / Scopes;
    vprofrec::StopWorker();

    constexpr double ScopesPerFrame = 900;      // of a busy map (30 s summaries of recorded games)
    const double tapUs = double(spent) / TicksPerMs() * 1000 / Frames, scopesUs = ScopesPerFrame * scopeNs / 1000;
    const double share = (tapUs + scopesUs) / 1000 / FrameMs * 100;
    char detail[200];
    snprintf(detail, sizeof detail, "%.2f us per frame (worst %.0f), scopes %.1f ns each: %.1f us; %.2f %% of a %.0f ms frame", tapUs, double(worst) / TicksPerMs() * 1000,
             scopeNs, scopesUs, share, FrameMs);
    Check(share < 1, "the game thread's cost is below 1 %", detail);
}

// The lines "vprof <two spaces per level><scope>  <ms> ms/frame ..." of the log's last summary. What the summary leaves out (scopes
// under 0.5 %) stays with the scope around it.
static int SplitLog(const wchar_t* path)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"r") || !f) { printf("cannot open the log\n"); return 2; }
    double stages[session::StageCount] = {}, frame = 0;
    std::vector<session::Stage> around;       // of the scopes that are open
    char line[512];
    while (fgets(line, sizeof line, f))
    {
        const char* text = strstr(line, " vprof");
        if (!text) continue;
        if (sscanf_s(text, " vprof: %*d frames, %lf ms/frame", &frame) == 1)
        {
            std::fill(std::begin(stages), std::end(stages), 0.0);
            stages[0] = frame;
            around.assign(1, session::Stage::Unnamed);
            continue;
        }
        const char* const unit = strstr(text, " ms/frame");
        if (!unit || around.empty()) continue;
        const char* name = text + sizeof(" vprof ") - 1;
        const size_t level = strspn(name, " ") / 2;
        name += strspn(name, " ");
        const char* number = unit;
        while (number > name && number[-1] != ' ') number--;
        std::string scope(name, number);
        scope.erase(scope.find_last_not_of(' ') + 1);
        around.resize((std::min)(around.size(), level + 1));
        const session::Stage outer = around.back(), own = session::KindOf(scope.c_str(), outer).stage;
        const double ms = atof(number);
        stages[size_t(own)] += ms;
        stages[size_t(outer)] -= ms;
        around.push_back(own);
    }
    fclose(f);
    printf("%.2f ms per frame\n", frame);
    for (size_t s = 0; s < session::StageCount; s++)
        if (std::abs(stages[s]) >= 0.005) printf("  %-14s %6.2f ms  %5.1f %%\n", session::NameOf(session::Stage(s)), stages[s], stages[s] / frame * 100);
    return 0;
}

// ---- 11

// As the Lua cost recorder does it: a thread with a timer of about 2 ms asks, and the game thread is busy with the answer for a while.
static std::atomic<bool> g_askedForAnswer, g_answering;
static std::atomic<uint32_t> g_stacksTaken, g_stacksAnswering;
static int NoteWhetherAnswering(void* thread, uint64_t* out, int, uint64_t*)
{
    if (SuspendThread(thread) == DWORD(-1)) return 0;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL;
    GetThreadContext(thread, &c);       // the thread stands still once this has returned
    g_stacksTaken++;
    g_stacksAnswering += g_answering;
    ResumeThread(thread);
    out[0] = c.Rip;
    return 1;
}
static void TestSamplerBesideTimer()
{
    constexpr double Seconds = 8, AnswerMs = 0.1, FrameMs = 100, SampledFromMs = 30;
    const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread asking([stop]
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const HANDLE waits[] = { stop, timer };
        uint32_t random = 0x9E3779B9;
        do
        {
            random ^= random << 13; random ^= random >> 17; random ^= random << 5;
            LARGE_INTEGER due;
            due.QuadPart = -10LL * (1000 + random % 2000);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            g_askedForAnswer = true;
        } while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0);
        CloseHandle(timer);
    });

    session::StackSampler sampler;
    sampler.SetThreads(GetCurrentThreadId(), 0);
    sampler.SetLimits(uint64_t(SampledFromMs * TicksPerMs()), session::StackSampler::NoLimit);     // no frame is kept
    sampler.clock.Begin(1, __rdtsc());
    Check(sampler.Start(NoteWhetherAnswering, TicksPerMs()), "the sampler starts");
    const uint64_t begun = __rdtsc(), end = begun + uint64_t(Seconds * 1000 * TicksPerMs());
    uint64_t answering = 0, frameEnd = begun;
    uint32_t frame = 1;
    for (uint64_t now = begun; now < end; now = __rdtsc())
    {
        if (now >= frameEnd) { sampler.clock.Begin(++frame, now); frameEnd = now + uint64_t(FrameMs * TicksPerMs()); }
        if (!g_askedForAnswer.exchange(false)) { YieldProcessor(); continue; }
        g_answering = true;
        SpinFor(AnswerMs);
        g_answering = false;
        answering += __rdtsc() - now;
    }
    const double share = double(answering) / double(__rdtsc() - begun);
    sampler.Stop();
    SetEvent(stop);
    asking.join();
    CloseHandle(stop);

    const double all = g_stacksTaken, found = all ? g_stacksAnswering / all : 0;
    char detail[120];
    snprintf(detail, sizeof detail, "%.2f %% of the time, %.2f %% of %.0f stacks", share * 100, found * 100, all);
    Check(all >= 1000 && found > share / 1.5 && found < share * 1.5, "stacks find what a timer sets off as often as it runs", detail);
}

// Waits for what the recorder's worker is about to do, however busy the computer is with other work, and no longer than a time that
// is far more than the worker ever needs: the checks after it say what has not come.
static void Soon(const std::function<bool()>& done)
{
    constexpr DWORD StepMs = 20, MostMs = 30000;
    for (DWORD waited = 0; waited < MostMs && !done(); waited += StepMs) Sleep(StepMs);
}

// ---- 12

static std::atomic<int> g_luaAsked;
static std::atomic<bool> g_luaRests;
static void TestNoFile(const std::wstring& folder)
{
    g_game = {};
    Make(folder + L"taken", 1);         // a file where the sessions folder would be
    session::Settings s = TestSettings(folder + L"taken\\");
    s.lua.frameRows = [](luacost::Row* out, uint32_t n) { g_luaAsked++; return LuaRows(out, n, 1); };
    s.lua.snapshot = [](luacost::Row* out, uint32_t n, bool) { g_luaAsked++; return LuaRows(out, n, g_game.luaFrame); };
    s.lua.rest = [](bool resting) { g_luaRests = resting; };
    const session::RecorderPtr r = session::StartRecorder(s);
    g_game.state = session::PlayState::Playing;
    g_game.map = "gm_nofile";
    const auto ticks = [](double ms) { return uint64_t(ms * TicksPerMs()); };
    constexpr uint32_t Frames = 20;
    constexpr double FrameMs = 1100;        // each a second of its own
    uint64_t time = __rdtsc() - ticks(2 * Frames * FrameMs + 1000);       // long over: nobody waits for their stages
    const auto play = [&](uint32_t from)
    {
        for (uint32_t n = from; n < from + Frames; n++) session::EndOfFrame(*r, n, time += ticks(FrameMs));
    };
    play(1);
    Soon([&] { return session::Failed(*r); });      // the worker has tried to make the file
    const int askedBefore = g_luaAsked;
    play(1 + Frames);
    bool told = false;
    for (const std::string& line : g_logged) told |= line.find("no file could be made") != std::string::npos;
    Check(session::Failed(*r) && !session::Recording(*r) && told, "no file can be made: the recorder says that it has failed");
    Check(g_luaRests && g_luaAsked == askedBefore, "after that the Lua recorder rests and is asked for nothing", std::to_string(g_luaAsked - askedBefore) + " times asked");
    DeleteFileW((folder + L"taken").c_str());
}

// ---- 13

static void TestLongStay(const std::wstring& folder)
{
    g_game = {};
    const session::RecorderPtr r = session::StartRecorder(TestSettings(folder));
    g_game.state = session::PlayState::Playing;
    g_game.map = "gm_long";
    const auto ticks = [](double ms) { return uint64_t(ms * TicksPerMs()); };
    uint64_t time = __rdtsc();
    uint32_t n = 0;
    // the clock runs ahead of the real one; every frame comes with its stages, so none is waited for
    const auto play = [&](uint32_t frames, double ms)
    {
        for (const uint32_t end = n + frames; n < end;)
        {
            session::StageTimes t{};
            t.number = ++n;
            session::TreeOfFrame(*r, t);
            session::EndOfFrame(*r, n, time += ticks(ms));
        }
    };
    constexpr uint32_t Before = 20, After = 5;
    // The stay's files as they are on disk once the worker has written all it has; of two, the one that was closed comes first.
    const auto written = [&]
    {
        session::HurryUp(*r);
        std::vector<ReadFile_> files;
        for (const std::wstring& name : Sessions(folder)) if (name.find(L"gm_long") != std::wstring::npos) files.push_back(Parse(Contents(folder + name)));
        if (files.size() == 2 && files[1].ended && !files[0].ended) std::swap(files[0], files[1]);
        return files;
    };
    const auto frameRows = [](const ReadFile_& f) { return f.rows.count(1) ? f.rows.at(1).size() : size_t(0); };
    // The Lua totals of a second are asked for only when the worker has taken the ones before, which it has when the frames that
    // came with them are on disk: every step waits for that.
    play(Before, 10);
    Soon([&] { const std::vector<ReadFile_> now = written(); return now.size() == 1 && frameRows(now[0]) == Before - 1; });
    time += ticks(4 * 3600 * 1000.0 + 60000);
    play(After, 1100);
    Soon([&] { const std::vector<ReadFile_> now = written(); return now.size() == 2 && now[0].ended && frameRows(now[1]) == After; });
    play(After, 1100);
    Soon([&] { const std::vector<ReadFile_> now = written(); return now.size() == 2 && frameRows(now[1]) == 2 * After && now[1].luaCells > 0; });
    const std::vector<ReadFile_> files = written();
    const bool two = files.size() == 2;
    Check(two && files[0].ended && !files[1].ended && frameRows(files[0]) == Before - 1 && frameRows(files[1]) == 2 * After,
          "a stay of over four hours goes on in a second file, and the first one is closed", std::to_string(files.size()) + " files");
    if (!two) return;
    Check(files[0].texts.find("next_part=2\n") != std::string::npos && files[1].texts.find("\npart=2\n") != std::string::npos,
          "the first file says that the stay goes on, and the second that it is the stay's second part");
    // the script's hook is called once a frame: the second file's rows count the frames since the first one's last, not all of the stay
    Check(files[1].luaMostCalls > 0 && files[1].luaMostCalls <= After, "its Lua rows count from the first file's end on", std::to_string(files[1].luaMostCalls) + " calls in a second");
}

// ---- 14

static void TestGeneratedFramesLog()
{
    const size_t first = g_logged.size();
    const auto lines = [&] { return std::vector<std::string>(g_logged.begin() + ptrdiff_t(first), g_logged.end()); };
    const auto last = [&](const char* text) { return g_logged.size() > first && g_logged.back().find(text) != std::string::npos; };
    session::GeneratedFramesLog log(Logged);
    G64FrameGenerationState state{ 1, 0, 0, 0, 144, 0, "switched off" };
    uint64_t ms = 0, counted = 0;
    // `seconds` of 70 frames each
    const auto play = [&](const char* map, double seconds)
    {
        for (int frame = 0; frame < int(seconds * 70); frame++)
        {
            ms += 14;
            state.generated += state.running;
            counted += log.Frame(state, map, ms);
        }
    };
    play("", 3);
    play("gm_construct", 5);
    play("", 3);
    Check(lines().empty(), "the option off: not a line about generated frames");

    state.chosen = state.chain = 1;
    state.reason = "no 3D scene";
    play("", 3);
    Check(lines().size() == 1 && last("does not run: no 3D scene"), "on, in the menu: why nothing is generated, once");
    state.running = 1;
    play("gm_construct", 10);
    Check(lines().size() == 2 && last("runs, on a monitor of 144 Hz"), "its start, once");
    state.running = 0;
    play("gm_construct", 0.5);
    state.running = 1;
    play("gm_construct", 5);
    Check(lines().size() == 2, "a stop of half a second is no line");
    state.running = 0;
    state.reason = "under 55 fps";
    play("gm_construct", 5);
    Check(lines().size() == 3 && last("stopped: under 55 fps"), "a stop that lasts, with its reason");
    state.generated = 0;
    state.running = 1;
    play("gm_construct", 2);
    play("", 0.5);
    Check(last("1190 pictures generated between 1575 frames of the game on gm_construct"), "the stay's summary; a counter that starts again is no loss", g_logged.back());
    Check(counted == 1190 + 35, "the pictures of each frame", std::to_string(counted));
    const size_t before = g_logged.size();
    log.EndStay();
    Check(g_logged.size() == before, "no second summary when the game ends in the menu");
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { printf("sessiontest.exe <empty folder>\n"); return 2; }
    setvbuf(stdout, nullptr, _IONBF, 0);        // what passed is still told when a check ends the program
    if (argc > 2 && !wcscmp(argv[1], L"--stages")) return SplitLog(argv[2]);
    std::wstring folder = argv[1];
    if (folder.back() != L'\\') folder += L'\\';
    CreateDirectoryW(folder.c_str(), nullptr);
    for (const std::wstring& old : Sessions(folder)) DeleteFileW((folder + old).c_str());
    TestRing();
    TestStages();
    TestTree();
    TestKnownFrames(folder);
    TestSlowFrame(folder);
    TestFolderAndLogs(folder);
    TestCost(folder);
    TestMissingSources(folder);
    TestMoments(folder);
    TestMarkerKey();
    TestSamplerBesideTimer();
    TestNoFile(folder);
    TestLongStay(folder);
    TestGeneratedFramesLog();
    for (const std::string& line : g_logged) printf("        log: %s\n", line.c_str());
    printf(g_failed ? "FAIL (%d)\n" : "PASS\n", g_failed);
    return g_failed ? 1 : 0;
}
