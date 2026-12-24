// Offline test of panelorder.h and spawnicons.h against the installed vgui2.dll and client.dll.
//
// Panel order: fake panels with vgui2's own VPanel vtable are moved by random depths through the vtable slot, once with the game's
// SetZPos and once with ours; both must leave the same order. A tile list is then filled and emptied as the spawn menu's Lua does it, timed.
//
// Spawn icons: the game's own paint (client.dll 76740) runs on fake icon panels over several frames. In the mapped client its base paint and
// its loader (77C90) are replaced: the loader takes a fixed time and gives the panel a material. The icons must all load, a frame must
// stay near the budget, a waiting icon must not load before its file was read, and removal must bring the game's behaviour back.
// The DLLs are mapped without running their start code, so the branch of the game's own queue (it needs tier0) does not run here.
#include "panelorder.h"
#include "spawnicons.h"
#include <algorithm>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

namespace
{
int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* MapGameDll(const wchar_t* relative)
{
    const std::wstring path = std::wstring(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\") + relative;
    return reinterpret_cast<unsigned char*>(LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES));
}

// ---- panel order ------------------------------------------------------------------------------------------------------

using panelorder::VPanel;
constexpr size_t RvaPanelVtable = 0x66B98;
constexpr size_t SetZPosIndex = (panelorder::RvaSetZPosSlot - RvaPanelVtable) / sizeof(void*);

struct PanelList
{
    explicit PanelList(void** vtable, size_t capacity) : order(capacity)
    {
        parent.vtable = vtable;
        parent.children = order.data();
    }
    void Append(VPanel* panel)
    {
        panel->vtable = parent.vtable;
        panel->parent = &parent;
        order[static_cast<size_t>(parent.childCount++)] = panel;
    }
    void RemoveLast() { parent.childCount--; }
    static void SetZPos(VPanel* panel, int depth) { reinterpret_cast<void (*)(VPanel*, int)>(panel->vtable[SetZPosIndex])(panel, depth); }

    VPanel parent{};
    std::vector<VPanel*> order;
};

std::vector<size_t> OrderAfterRandomMoves(void** vtable, unsigned seed)
{
    std::mt19937 random(seed);
    const size_t count = 1 + random() % 40;
    std::vector<VPanel> panels(count);
    PanelList list(vtable, count);
    std::vector<size_t> orders;
    const auto record = [&] { for (int i = 0; i < list.parent.childCount; i++) orders.push_back(static_cast<size_t>(list.order[static_cast<size_t>(i)] - panels.data())); };
    for (VPanel& panel : panels)
    {
        list.Append(&panel);
        PanelList::SetZPos(&panel, static_cast<int>(random() % 12) - 6);
        record();
    }
    for (int move = 0; move < 60; move++)
    {
        PanelList::SetZPos(&panels[random() % count], move % 10 ? static_cast<int>(random() % 12) - 6 : static_cast<int>(random()));
        record();
    }
    return orders;
}

double FillAndEmptyTileListMs(void** vtable, size_t count)
{
    std::vector<VPanel> panels(count);
    PanelList list(vtable, count);
    const uint64_t start = spawnicons::Ticks();
    for (VPanel& panel : panels)   // DTileLayout:OnChildAdded
    {
        list.Append(&panel);
        PanelList::SetZPos(&panel, list.parent.childCount);
    }
    for (int removed = 0; removed < 20; removed++)   // DTileLayout:OnChildRemoved
    {
        list.RemoveLast();
        for (int i = 0; i < list.parent.childCount; i++) PanelList::SetZPos(list.order[static_cast<size_t>(i)], i + 1);
    }
    return static_cast<double>(spawnicons::Ticks() - start) / spawnicons::TicksPerMs();
}

void TestPanelOrder()
{
    unsigned char* vgui2 = MapGameDll(L"bin\\win64\\vgui2.dll");
    if (!vgui2) { Check(false, "vgui2.dll could not be mapped"); return; }
    if (const char* why = panelorder::CheckSite(vgui2)) { Check(false, why); return; }
    void** vtable = reinterpret_cast<void**>(vgui2 + RvaPanelVtable);

    constexpr unsigned Rounds = 3000;
    constexpr size_t Icons = 3000;
    std::vector<std::vector<size_t>> stock;
    for (unsigned seed = 0; seed < Rounds; seed++) stock.push_back(OrderAfterRandomMoves(vtable, seed));
    const double stockMs = FillAndEmptyTileListMs(vtable, Icons);

    Check(panelorder::Hook(vgui2), "the panel vtable could not be written");
    Check(panelorder::CheckSite(vgui2) != nullptr, "a patched vgui2.dll must not be patched again");
    unsigned different = 0;
    for (unsigned seed = 0; seed < Rounds; seed++) different += OrderAfterRandomMoves(vtable, seed) != stock[seed];
    Check(!different, "an order differs from the game's");
    Check(panelorder::g_calls > 0, "the calls did not reach our function");
    const double oursMs = FillAndEmptyTileListMs(vtable, Icons);

    VPanel orphan{};
    orphan.vtable = vtable;
    PanelList::SetZPos(&orphan, -3);
    Check(orphan.depth == -3, "a panel without a parent keeps its depth");

    Check(!panelorder::Unhook(vgui2) && !panelorder::CheckSite(vgui2), "removal restores the vtable");
    std::printf("panel order: %u random lists in the game's order; %zu tiles added and 20 removed: %.1f ms before, %.1f ms now\n",
                Rounds, Icons, stockMs, oursMs);
}

// ---- spawn icons ------------------------------------------------------------------------------------------------------

constexpr size_t RvaBasePaint = 0x54EB60, RvaQueueCvar = 0x8F9048;
constexpr size_t PanelMaterial = 0x2C0;
constexpr double LoadMs = 1.0;

unsigned char* g_client;
size_t g_loadedEarly;   // icons loaded while their file was still being read

struct IconPanel
{
    alignas(16) unsigned char bytes[0x300]{};

    explicit IconPanel(const std::string& name) { new (bytes + spawnicons::PanelIconName) std::string(name); }
    ~IconPanel() { reinterpret_cast<std::string*>(bytes + spawnicons::PanelIconName)->~basic_string(); }
    IconPanel(const IconPanel&) = delete;
    IconPanel& operator=(const IconPanel&) = delete;
    bool Loaded() const { return *reinterpret_cast<void* const*>(bytes + PanelMaterial) != nullptr; }
};

void FakeLoad(void* panel)
{
    if (spawnicons::g_files && spawnicons::g_files->StateOf(spawnicons::IconName(panel)) == spawnicons::FileWarmer::State::Reading) g_loadedEarly++;
    const uint64_t until = spawnicons::Ticks() + static_cast<uint64_t>(LoadMs * spawnicons::TicksPerMs());
    while (spawnicons::Ticks() < until) YieldProcessor();
    *reinterpret_cast<void**>(static_cast<unsigned char*>(panel) + PanelMaterial) = panel;
}

struct FakeClient
{
    // Of spawnicon_queue the paint reads the override text (0x78, none here) and the value (0x58, off).
    alignas(8) unsigned char cvar[0x80]{};
    alignas(8) unsigned char globals[0x40]{};

    void Install()
    {
        const unsigned char ret = 0xC3;
        enginepatch::WriteCode(g_client + RvaBasePaint, &ret, 1);
        unsigned char* cvarAt = cvar;
        unsigned char* globalsAt = globals;
        enginepatch::WriteCode(g_client + RvaQueueCvar, &cvarAt, sizeof cvarAt);
        enginepatch::WriteCode(g_client + spawnicons::RvaGlobals, &globalsAt, sizeof globalsAt);
    }
    void NextFrame()
    {
        int frame;
        memcpy(&frame, globals + spawnicons::GlobalsFrameCount, sizeof frame);
        frame++;
        memcpy(globals + spawnicons::GlobalsFrameCount, &frame, sizeof frame);
    }
};

struct PaintRun
{
    int frames = 0;
    double firstMs = 0, worstMs = 0;
};

PaintRun PaintUntilLoaded(FakeClient& client, const std::vector<std::unique_ptr<IconPanel>>& icons, bool countFrames)
{
    const auto paint = reinterpret_cast<void (*)(void*)>(g_client + spawnicons::PaintSite.rva);
    PaintRun run;
    while (run.frames < 5000 && !std::all_of(icons.begin(), icons.end(), [](const auto& icon) { return icon->Loaded(); }))
    {
        if (countFrames) client.NextFrame();
        const uint64_t start = spawnicons::Ticks();
        for (const auto& icon : icons) paint(icon->bytes);
        const double ms = static_cast<double>(spawnicons::Ticks() - start) / spawnicons::TicksPerMs();
        if (!run.frames) run.firstMs = ms;
        run.worstMs = (std::max)(run.worstMs, ms);
        run.frames++;
        Sleep(1);
    }
    return run;
}

std::vector<std::unique_ptr<IconPanel>> MakeIcons(size_t count, const char* folder)
{
    std::vector<std::unique_ptr<IconPanel>> icons;
    for (size_t i = 0; i < count; i++) icons.push_back(std::make_unique<IconPanel>(std::string(folder) + "\\model" + std::to_string(i) + ".png"));
    return icons;
}

void TestSpawnIcons()
{
    g_client = MapGameDll(L"garrysmod\\bin\\win64\\client.dll");
    if (!g_client) { Check(false, "client.dll could not be mapped"); return; }
    if (const char* why = spawnicons::CheckSite(g_client)) { Check(false, why); return; }

    // The icon files: 200 loose ones; icons beyond them have no file, as those that come from a pack.
    wchar_t temporary[MAX_PATH];
    GetTempPathW(MAX_PATH, temporary);
    const std::wstring materials = std::wstring(temporary) + L"gthruster-spawnicons-" + std::to_wstring(GetCurrentProcessId()) + L"\\";
    const std::wstring folder = materials + L"spawnicons\\";
    CreateDirectoryW(materials.c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    constexpr size_t LooseIcons = 200, Icons = 250;
    const std::vector<char> picture(20000, 'x');
    const auto fileOf = [&](size_t i) { return folder + L"model" + std::to_wstring(i) + L".png"; };
    for (size_t i = 0; i < LooseIcons; i++)
    {
        const HANDLE file = CreateFileW(fileOf(i).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD written = 0;
        Check(file != INVALID_HANDLE_VALUE && WriteFile(file, picture.data(), static_cast<DWORD>(picture.size()), &written, nullptr), "an icon file could not be written");
        CloseHandle(file);
    }

    unsigned char* stub = enginepatch::AllocateNear(g_client, spawnicons::StubSize);
    Check(stub && spawnicons::Hook(g_client, stub, materials), "the paint could not be patched");
    Check(spawnicons::CheckSite(g_client) != nullptr, "a patched client.dll must not be patched again");

    FakeClient client;
    client.Install();
    unsigned char originalLoad[enginepatch::AbsoluteJumpSize], fakeLoad[enginepatch::AbsoluteJumpSize];
    memcpy(originalLoad, g_client + spawnicons::LoadSite.rva, sizeof originalLoad);
    enginepatch::WriteAbsoluteJump(fakeLoad, reinterpret_cast<const void*>(&FakeLoad));
    enginepatch::WriteCode(g_client + spawnicons::LoadSite.rva, fakeLoad, sizeof fakeLoad);

    const auto icons = MakeIcons(Icons, "spawnicons");
    const PaintRun run = PaintUntilLoaded(client, icons, true);
    const spawnicons::Report& report = spawnicons::g_report;
    const double worstLoadMs = static_cast<double>(report.worstFrameTicks) / spawnicons::TicksPerMs();
    Check(report.loaded == Icons, "every icon loads exactly once");
    Check(run.frames >= static_cast<int>(Icons * LoadMs / (spawnicons::FrameBudgetMs + LoadMs)), "the loads are spread over frames");
    Check(worstLoadMs < spawnicons::FrameBudgetMs + LoadMs * 3, "a frame loads for the budget and one icon at most");
    Check(g_loadedEarly == 0, "no icon loads while its file is being read");
    Check(spawnicons::g_files->filesRead > LooseIcons / 2 && spawnicons::g_files->filesRead <= LooseIcons, "the files of waiting icons are read ahead");
    std::printf("spawn icons: %zu icons of %.0f ms: first frame %.1f ms, worst %.1f ms, %d frames; %llu files read ahead\n",
                Icons, LoadMs, run.firstMs, run.worstMs, run.frames, spawnicons::g_files->filesRead.load());

    const PaintRun still = PaintUntilLoaded(client, MakeIcons(12, "still"), false);
    Check(still.frames < 5000, "icons also load while the frame counter stands still");

    // Icons that go away while their files are being read, then removal: no reader may be left behind.
    const auto paint = reinterpret_cast<void (*)(void*)>(g_client + spawnicons::PaintSite.rva);
    client.NextFrame();
    for (const auto& icon : MakeIcons(100, "gone")) paint(icon->bytes);
    Check(!spawnicons::Unhook(g_client, stub), "removal restores the paint");
    const uint64_t loadedBefore = report.loaded;
    client.NextFrame();
    const PaintRun stock = PaintUntilLoaded(client, MakeIcons(20, "stock"), true);
    Check(stock.frames == 1 && report.loaded == loadedBefore, "after removal the first frame loads everything, as in the game");

    enginepatch::WriteCode(g_client + spawnicons::LoadSite.rva, originalLoad, sizeof originalLoad);
    Check(!spawnicons::CheckSite(g_client), "the functions are the known build's again");

    // The game's own queue: its branch calls the loader from another place, which stays the game's.
    Check(enginepatch::CallsFunction(g_client, 0x76814, spawnicons::LoadSite.rva), "the queue's own call is untouched");

    for (size_t i = 0; i < LooseIcons; i++) DeleteFileW(fileOf(i).c_str());
    RemoveDirectoryW(folder.c_str());
    RemoveDirectoryW(materials.c_str());
}
}

int main()
{
    TestPanelOrder();
    TestSpawnIcons();
    std::printf(g_failures ? "spawn menu: FAILED (%d)\n" : "spawn menu: PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
