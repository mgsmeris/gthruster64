// The loading bar follows the time a load takes, and only moves forward.
//
// The bar is the engine's: CEngineVGui (engine 24BAF0) turns a progress number into a share of
// the bar and hands it to GameUI.dll (CGameUI::UpdateProgressBar, vtable 13DBE8 slot 60), whose
// dialog stands in front of the loading page. While joining a server the engine's numbers are:
//   - string tables 25% to 75%: the part of one table is taken from the next NUMBER (18, 75%),
//     not from the next entry of the list (the map, 45%), so half the bar passes at once;
//   - every step of the map: nothing. Its number (3) is below the string tables' (17), and the
//     engine drops a lower number as a step back. The bar stands at 79% for the whole map;
//   - GMod's own "Client info sent!" 89%, then the engine's signon data 85%: a step back;
//   - 90% for all of the client Lua and the reload of the materials;
//   - a download sets the bar to its own share of the files, whatever it showed before.
//
// Here the share is the time gone in the load by the steps of the last complete load of the map:
// loadscreen.h tells every step (engine log, Lua files, materials), a load keeps the time of
// those at least 40 ms apart, and the next load of the map moves to a step's time when that step
// comes. Between two steps the bar moves with the clock and slows down before the next one. A
// map without a list uses the newest list of the same kind (server or local), else a rough plan.
// Downloads move it through a part of what is left. The engine's status texts are passed on.
//
// With engine_load on, the bar's value comes from the load graph's weighted progress instead (engine/load.h,
// Journey): the three functions of Bar below hand it the plan and the steps and ask it for the value. The
// time plan above stays as the source of the weights and as the bar when the switch is off.
//
// Hooks: three slots of CGameUI's vtable, pointer swaps. Outside a load every value is passed on.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <share.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace loadbar
{
// engine.dll
constexpr size_t RvaGameUiPtr = 0xDA07F0, RvaTablePtr = 0xDA0C18, RvaRemoteTable = 0x4F6230, RvaCustomReturn = 0x24BAD7;
inline const unsigned char CustomCall[] = { 0x0F, 0x28, 0xCE, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x60 };   // ends at RvaCustomReturn
// GameUI.dll
constexpr size_t RvaUiVt = 0x13DBE8, RvaStarted = 0x239F0, RvaFinished = 0x23980, RvaUpdate = 0x244D0;
inline const unsigned char UpdateCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
                                            0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x49, 0x8B, 0xF0, 0x48, 0x8B, 0xF9, 0x32, 0xDB };

constexpr float Top = 0.99f;                         // the engine's own last value
constexpr uint32_t Magic = 0x31424C47;               // "GLB1"
constexpr size_t MaxMarks = 4000;
constexpr double Apart = 40;

struct Mark { uint64_t key; float ms; };
struct Plan
{
    std::vector<Mark> marks;                         // rising times
    float total = 0;
    bool rough = false;                              // assumed, not measured
    std::unordered_map<uint64_t, uint32_t> at;
    void Index() { at.clear(); for (uint32_t i = 0; i < marks.size(); i++) at.emplace(marks[i].key, i); }
};

inline uint64_t Hash(const char* s)
{
    uint64_t h = 14695981039346656037ull;
    for (; *s; s++) h = (h ^ static_cast<unsigned char>(*s)) * 1099511628211ull;
    return h;
}
// The n-th time a step comes is a step of its own.
inline uint64_t Key(uint64_t name, uint32_t n) { return (name ^ n) * 0x9E3779B97F4A7C15ull; }

// A plan for the first load ever: rough shares of a server join, assumed, not measured per step.
inline Plan RoughPlan(bool remote)
{
    Plan p;
    p.total = remote ? 60000.f : 40000.f;
    p.rough = true;
    if (remote)
        for (auto& [name, ms] : { std::pair{ "CClientState::SetSignonState: start 3", 5000.f }, { "RecomputeSurfaceFlags", 14000.f },
                                  { "CClientState::SetSignonState: start 5", 28000.f } })
            p.marks.push_back({ Key(Hash(name), 1), ms });
    p.Index();
    return p;
}

// Game thread only. Times in ms; nothing here reads a clock.
struct Bar
{
    bool active = false;
    float shown = 0;                                 // what the bar shows; during a load it never falls
    Plan plan;
    std::vector<Mark> seen;
    std::unordered_map<uint64_t, uint32_t> count;
    double start = 0, paused = 0;                    // load clock: now - start - paused (downloads are not part of a plan)
    double at = 0, until = 0, since = 0;             // plan time at `since`, and of the next step
    double from = 0;                                 // plan time that `base` belongs to
    float base = 0;
    uint32_t next = 0;                               // the plan's first mark not passed
    double pace = 1;                                 // how much longer than a measured plan this load took so far
    bool downloading = false;                        // since lastDownload the plan's clock stands
    double lastDownload = 0;
    float downRoom = 0, downMost = 0;                // the downloads' part of the bar, and how much of it is used

    // Set by engine_load: the plan was chosen, a step of it was reached (`loadMs` into the load, without
    // downloads), and the value for the bar from 0 to 1. Without them the time plan below drives the bar.
    void (*onPlan)(const Plan& plan) = nullptr;
    void (*onStep)(uint64_t key, double loadMs) = nullptr;
    float (*progress)(double loadMs) = nullptr;

    double PlanTime(double now) const
    {
        double gap = until - at, t = (now - since) / pace;
        if (gap <= 0 || t <= 0) return at;
        double x = t / gap;                          // straight for 80% of the step, then ever slower
        return at + gap * (x < 0.8 ? x : 1 - 0.2 * std::exp(-(x - 0.8) / 0.2));
    }
    float Advance(double now)
    {
        if (!active || downloading) return shown;
        if (progress)
        {
            shown = (std::max)(shown, (std::min)(Top * progress(now - start - paused), Top));
            return shown;
        }
        double left = plan.total - from;
        if (left > 0)
        {
            float f = base + static_cast<float>((Top - base) * (PlanTime(now) - from) / left);
            shown = (std::max)(shown, (std::min)(f, Top));
        }
        return shown;
    }
    void Place(uint32_t i, double now)               // the plan's mark i was passed at `now`
    {
        at = plan.marks[i].ms;
        if (onStep) onStep(plan.marks[i].key, now - start - paused);
        next = i + 1;
        until = next < plan.marks.size() ? plan.marks[next].ms : plan.total;
        since = now;
        pace = at > 1000 && !plan.rough ? (std::min)(4.0, (std::max)(0.4, (now - start - paused) / at)) : 1;
    }
    void Use(Plan p, double now)                     // also in the middle of a load: goes on from what is shown
    {
        Advance(now);
        plan = std::move(p);
        if (onPlan) onPlan(plan);
        at = 0; next = 0; since = now; pace = 1;
        until = plan.marks.empty() ? plan.total : plan.marks[0].ms;
        for (size_t i = seen.size(); i-- > 0;)
            if (auto it = plan.at.find(seen[i].key); it != plan.at.end()) { Place(it->second, start + paused + seen[i].ms); break; }
        base = shown;
        from = PlanTime(now);
    }
    void Begin(double now, Plan p)
    {
        active = false;                              // the last load's plan must not move the bar
        seen.clear(); count.clear();
        start = now; paused = 0; downloading = false; downRoom = downMost = 0;
        Use(std::move(p), now);
        active = true;
    }
    void Step(const char* name, double now)
    {
        if (!active) return;
        EndDownload(now);
        uint64_t h = Hash(name), key = Key(h, ++count[h]);
        double ms = now - start - paused;
        if (seen.size() < MaxMarks && ms - (seen.empty() ? 0 : seen.back().ms) >= Apart) seen.push_back({ key, static_cast<float>(ms) });
        auto it = plan.at.find(key);
        if (it == plan.at.end() || it->second < next) return;
        Advance(now);
        Place(it->second, now);
    }
    // share: how much of the downloads is there. All of a load's downloads together take up to 30% of
    // the bar, half of what is left at most. The engine calls only when a segment or the text changed,
    // so a download lasts until a step or another status comes.
    void Download(double now, float share)
    {
        if (!active) return;
        if (!downloading)
        {
            Advance(now);
            at = PlanTime(now);
            if (downRoom == 0) downRoom = (std::min)(0.3f, (Top - shown) / 2);
            downloading = true;
            lastDownload = now;
        }
        share = (std::min)(share, 1.f);
        if (!(share > downMost)) return;             // also not-a-number (0 of 0 bytes)
        shown = (std::min)(Top, shown + downRoom * (share - downMost));
        downMost = share;
    }
    void EndDownload(double now)
    {
        if (!downloading) return;
        downloading = false;
        paused += now - lastDownload;
        since = now;
        base = shown;
        from = at;
    }
    // The list of a complete load; empty when it ended early.
    Plan End(double now, bool complete)
    {
        Plan p;
        EndDownload(now);
        if (active && complete) { p.marks = std::move(seen); p.total = static_cast<float>(now - start - paused); }
        active = false;
        seen.clear(); count.clear();
        if (!complete) shown = 0;
        return p;
    }
};

// ---- lists on disk ---------------------------------------------------------------------------
inline wchar_t g_dir[MAX_PATH];                      // with a trailing backslash

inline bool Save(const wchar_t* path, const Plan& p)
{
    std::wstring tmp = std::wstring(path) + L".tmp";
    FILE* f = _wfsopen(tmp.c_str(), L"wb", _SH_DENYWR);
    if (!f) return false;
    uint32_t head[2] = { Magic, static_cast<uint32_t>(p.marks.size()) };
    fwrite(head, 4, 2, f);
    fwrite(&p.total, 4, 1, f);
    for (auto& m : p.marks) { fwrite(&m.key, 8, 1, f); fwrite(&m.ms, 4, 1, f); }
    bool ok = !ferror(f);
    ok = !fclose(f) && ok;
    if (ok && MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

// False for a missing or damaged file; p is then empty.
inline bool Load(const wchar_t* path, Plan& p)
{
    p = {};
    FILE* f = _wfsopen(path, L"rb", _SH_DENYNO);
    if (!f) return false;
    uint32_t head[2];
    bool ok = fread(head, 4, 2, f) == 2 && head[0] == Magic && head[1] <= MaxMarks && fread(&p.total, 4, 1, f) == 1 && p.total > 0 && p.total < 1e7f;
    float last = 0;
    for (uint32_t i = 0; ok && i < head[1]; i++)
    {
        Mark m;
        ok = fread(&m.key, 8, 1, f) == 1 && fread(&m.ms, 4, 1, f) == 1 && m.ms >= last && m.ms <= p.total;
        last = m.ms;
        p.marks.push_back(m);
    }
    ok = ok && fgetc(f) == EOF;
    fclose(f);
    if (!ok) p = {};
    p.Index();
    return ok;
}

// Newest first.
inline std::vector<std::wstring> Lists(const wchar_t* pattern)
{
    struct F { FILETIME t; std::wstring n; };
    std::vector<F> v;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((std::wstring(g_dir) + pattern).c_str(), &d);
    if (h != INVALID_HANDLE_VALUE)
    {
        do v.push_back({ d.ftLastWriteTime, d.cFileName }); while (FindNextFileW(h, &d));
        FindClose(h);
    }
    std::sort(v.begin(), v.end(), [](const F& a, const F& b) { return CompareFileTime(&a.t, &b.t) > 0; });
    std::vector<std::wstring> out;
    for (auto& f : v) out.push_back(std::wstring(g_dir) + f.n);
    return out;
}

inline std::wstring ListPath(const char* map, bool remote)
{
    std::wstring p = g_dir;
    for (const char* c = map; *c; c++)
        p += static_cast<wchar_t>((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' ? *c : '_');
    return p + (remote ? L".server.glb" : L".local.glb");
}

// ---- the game's side -------------------------------------------------------------------------
using UpdateFn = bool (*)(void*, float, const char*);
using StartedFn = void (*)(void*, bool);
using FinishedFn = void (*)(void*, bool, const char*, const char*);
inline Bar g_bar;
inline unsigned char* g_engine;
inline bool (*g_mainThread)();
inline double (*g_now)();
inline void (*g_log)(const char* fmt, ...);
inline UpdateFn g_origUpdate;
inline StartedFn g_origStarted;
inline FinishedFn g_origFinished;
inline void** g_slots;                               // CGameUI's vtable while hooked
inline bool g_wanted, g_tried, g_remote;
inline char g_map[64];
inline float g_pushed;                               // the last value given to the dialog
inline double g_lastValue;                           // when the engine last gave a value

inline void* Ui() { return *reinterpret_cast<void**>(g_engine + RvaGameUiPtr); }

inline bool HookUpdate(void* ui, float f, const char* text)
{
    if (!g_mainThread()) return g_origUpdate(ui, f, text);
    const double now = g_now();
    g_lastValue = now;
    if (!g_bar.active)
    {
        // after a load the last values ("Fully connected!" 95%) are below the end
        if (g_bar.shown < Top || f <= 0.05f) g_bar.shown = f;
        return g_origUpdate(ui, g_pushed = g_bar.shown, text);
    }
    // GMod's fixed values come the same way as a download's, and a download can have the same value:
    // those neither move nor end one. A stage of the engine's own ends it.
    if (_ReturnAddress() != g_engine + RvaCustomReturn) g_bar.EndDownload(now);
    else if (f != 0.01f && f != 0.79f && f != 0.8f && f != 0.89f) g_bar.Download(now, f);
    return g_origUpdate(ui, g_pushed = g_bar.Advance(now), text);
}

// The dialog opens at 0. In the middle of a load, or right after "connected" (15%), it goes on.
inline void HookStarted(void* ui, bool dialog)
{
    g_origStarted(ui, dialog);
    if (!g_mainThread()) return;
    if (g_bar.active || (g_bar.shown < Top && g_now() - g_lastValue < 1000)) g_origUpdate(ui, g_pushed = g_bar.shown, nullptr);
    else g_bar.shown = g_pushed = 0;
}

inline void HookFinished(void* ui, bool error, const char* why, const char* more)
{
    g_origFinished(ui, error, why, more);
    if (g_mainThread() && !g_bar.active) g_bar.shown = g_pushed = 0;
}

inline const char* Check(unsigned char* en, unsigned char* ui)
{
    if (memcmp(en + RvaCustomReturn - sizeof CustomCall, CustomCall, sizeof CustomCall)) return "engine.dll differs from the known build";
    auto vt = reinterpret_cast<unsigned char**>(ui + RvaUiVt);
    if (memcmp(ui + RvaUpdate, UpdateCode, sizeof UpdateCode) || vt[0x50 / 8] != ui + RvaStarted || vt[0x58 / 8] != ui + RvaFinished || vt[0x60 / 8] != ui + RvaUpdate)
        return "GameUI.dll differs from the known build (or is already hooked)";
    return nullptr;
}

inline bool Swap(void** at, void* value)
{
    DWORD old;
    if (!VirtualProtect(at, sizeof *at, PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(at, value);
    VirtualProtect(at, sizeof *at, old, &old);
    return true;
}

inline void Remove()
{
    g_wanted = false;
    if (!g_slots) return;
    if (g_slots[10] == reinterpret_cast<void*>(&HookStarted)) Swap(g_slots + 10, reinterpret_cast<void*>(g_origStarted));
    if (g_slots[11] == reinterpret_cast<void*>(&HookFinished)) Swap(g_slots + 11, reinterpret_cast<void*>(g_origFinished));
    if (g_slots[12] == reinterpret_cast<void*>(&HookUpdate)) Swap(g_slots + 12, reinterpret_cast<void*>(g_origUpdate));
    g_slots = nullptr;
    g_bar.active = false;
}

inline const char* Install(unsigned char* en, unsigned char* ui)
{
    if (const char* why = Check(en, ui)) return why;
    g_engine = en;
    g_origStarted = reinterpret_cast<StartedFn>(ui + RvaStarted);
    g_origFinished = reinterpret_cast<FinishedFn>(ui + RvaFinished);
    g_origUpdate = reinterpret_cast<UpdateFn>(ui + RvaUpdate);
    g_slots = reinterpret_cast<void**>(ui + RvaUiVt);
    if (Swap(g_slots + 10, reinterpret_cast<void*>(&HookStarted)) && Swap(g_slots + 11, reinterpret_cast<void*>(&HookFinished)) &&
        Swap(g_slots + 12, reinterpret_cast<void*>(&HookUpdate))) return nullptr;
    Remove();
    return "could not write a pointer";
}

// Game thread, after a frame: GameUI.dll is loaded after this module.
inline void InstallOnce()
{
    if (!g_wanted || g_tried) return;
    void* ui = Ui();
    if (!ui) return;
    g_tried = true;
    auto dll = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"GameUI.dll"));
    const char* why = !dll || *static_cast<unsigned char**>(ui) != dll + RvaUiVt ? "the game's UI is not GameUI.dll's" : Install(g_engine, dll);
    if (g_log) g_log("loading: bar by measured time %s%s", why ? "not installed: " : "on", why ? why : "");
}

// Game thread: gives the dialog the new value when it moved by 1%. Not inside a frame.
inline void Push(double now)
{
    if (!g_slots || !g_bar.active || g_bar.Advance(now) < g_pushed + 0.01f) return;
    if (void* ui = Ui()) g_origUpdate(ui, g_pushed = g_bar.shown, nullptr);
}

inline void Begin(double now)
{
    if (!g_slots) return;
    g_remote = *reinterpret_cast<unsigned char**>(g_engine + RvaTablePtr) == g_engine + RvaRemoteTable;
    g_map[0] = 0;
    if (g_bar.shown >= Top) g_bar.shown = 0;         // what the last load left
    Plan p;
    bool found = false;
    for (auto& f : Lists(g_remote ? L"*.server.glb" : L"*.local.glb")) if ((found = Load(f.c_str(), p))) break;
    g_bar.Begin(now, found ? std::move(p) : RoughPlan(g_remote));
}

inline void Map(const char* map, double now)
{
    if (!g_bar.active) return;
    strncpy_s(g_map, map, _TRUNCATE);
    Plan p;
    if (Load(ListPath(map, g_remote).c_str(), p)) g_bar.Use(std::move(p), now);
}

inline void End(bool complete, double now)
{
    if (!g_bar.active) return;
    const float was = g_bar.Advance(now);
    Plan p = g_bar.End(now, complete);
    if (!complete || !g_map[0] || p.marks.empty()) return;
    CreateDirectoryW(std::wstring(g_dir, wcslen(g_dir) - 1).c_str(), nullptr);
    bool ok = Save(ListPath(g_map, g_remote).c_str(), p);
    auto all = Lists(L"*.glb");
    for (size_t i = 40; i < all.size(); i++) DeleteFileW(all[i].c_str());
    if (g_log) g_log("loading bar: stood at %.0f%% when the load was complete; list of %zu steps %s", was * 100, p.marks.size(), ok ? "saved" : "could not be saved");
    g_bar.shown = Top;
}
}
