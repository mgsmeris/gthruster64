// Offline test of the render distance slider and the anti-aliasing list in the Advanced video options (gameui_video.h):
// videooptionstest.exe
//  1. the installed GameUI.dll, mapped without running any of its start-up code: the checks accept the known build and refuse a
//     changed byte in the slider's functions and a changed slot in its table;
//  2. GameUI's own slider functions run on a slider without a window (the calls into the rest of vgui are stubs): from the place
//     the slider gives its nob for a step, the nob's place gives that step back, and dragging reaches every step in order;
//  3. the anti-aliasing list when the renderer refuses a method while the page is open: GameUI's own RemoveAll empties a list
//     whose items, user data and renderer are stand-ins; the refused method leaves it and is never the one chosen, and what the
//     player had chosen stays chosen;
//  4. the generated frames row against a stand-in for the renderer's exports, which this program exports itself and the page finds by
//     name: what it offers in each state of the renderer, and what OK sets and writes.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gameui_video.h"

// The renderer, as the generated frames row sees it.
namespace renderer {
G64FrameGenerationState state;
bool draws;      // our material system draws the game
int calls;       // of the setter
}
#pragma comment(linker, "/EXPORT:Sa12SetFrameGeneration")
#pragma comment(linker, "/EXPORT:Sa12FrameGenerationState")
#pragma comment(linker, "/EXPORT:G64RenderClosedFrames")
extern "C" void Sa12SetFrameGeneration(bool on)
{
    renderer::calls++;
    renderer::state.chosen = on;
}
extern "C" void Sa12FrameGenerationState(G64FrameGenerationState* out) { *out = renderer::state; }
extern "C" bool G64RenderClosedFrames(uint64_t* closed, unsigned long* renderThread)
{
    *closed = 1;
    *renderThread = 0;
    return renderer::draws;
}

namespace {

int g_failures;
void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

constexpr const wchar_t* kGameUiPath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\GameUI.dll";
constexpr size_t kSliderMovedSlot = 0x750 / 8, kFieldNobX = 0x1C4;
constexpr float kNobWidth = 8.0f;   // the stock slider's
constexpr int kLastStep = farview::StepCount - 1;

int g_trackWide;
void StubCall(void*) {}
// Stock's GetTrackRect for a control g_trackWide + the nob's width wide.
void StubTrackRect(void*, int& x, int& y, int& wide, int& tall) { x = 0; y = 8; wide = g_trackWide; tall = 4; }

// The bytes of a slider its functions read, with the vtable the page gives it: the slots of Panel are stubs.
struct BareSlider {
    alignas(16) unsigned char bytes[gameui_video::SliderBytes] = {};
    void* table[1 + gameui_video::SliderSlots] = {};

    BareSlider()
    {
        using namespace gameui_video;
        memcpy(table, g_state.sliderVt, sizeof table);
        for (size_t slot = 0; slot < VtSliderSetValue / 8; slot++) table[1 + slot] = reinterpret_cast<void*>(&StubCall);
        table[1 + VtSliderTrackRect / 8] = reinterpret_cast<void*>(&StubTrackRect);
        table[1 + kSliderMovedSlot] = reinterpret_cast<void*>(&StubCall);
        *reinterpret_cast<void***>(bytes) = table + 1;
        *reinterpret_cast<float*>(bytes + FieldSliderNobWidth) = kNobWidth;
        Virtual<void (*)(void*, int, int)>(bytes, VtSliderSetRange)(bytes, 0, kLastStep);
    }
    void set(int step) { gameui_video::Virtual<gameui_video::SliderSetValueFn>(bytes, gameui_video::VtSliderSetValue)(bytes, step, true); }
    int value() { return gameui_video::SliderValue(bytes); }
    int nobX() const { return *reinterpret_cast<const int*>(bytes + kFieldNobX); }
    // What OnCursorMoved does with the nob's place.
    void dragTo(int x) { set(gameui_video::Virtual<gameui_video::SliderEstimateFn>(bytes, gameui_video::VtSliderEstimate)(bytes, x, 0)); }
};

bool ChangeRefused(unsigned char* at, const char* (*check)(const unsigned char*), const unsigned char* ui)
{
    DWORD old;
    if (!VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *at ^= 1;
    const bool refused = check(ui) != nullptr;
    *at ^= 1;
    VirtualProtect(at, 1, old, &old);
    return refused && !check(ui);
}

// ---- the anti-aliasing list
// Puts a jump to `to` over a function of the mapped GameUI.dll (this process's copy of the page). KeyValues need tier0 and vstdlib,
// which this mapping does not load.
bool Redirect(size_t rva, void* to)
{
    unsigned char* at = gameui_video::g_state.ui + rva;
    DWORD old;
    if (!VirtualProtect(at, 14, PAGE_EXECUTE_READWRITE, &old)) return false;
    const unsigned char jump[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
    memcpy(at, jump, sizeof jump);
    memcpy(at + sizeof jump, &to, sizeof to);
    VirtualProtect(at, 14, old, &old);
    return FlushInstructionCache(GetCurrentProcess(), at, 14) != 0;
}

struct FakeItem {
    void** vt;
    int packed;
    bool deleted;
};
// vgui::Menu as DeleteAllItems walks it: a CUtlLinkedList of items, the three lists of their ids and the separators.
constexpr size_t kMenuNodes = 0x1E0, kMenuHead = 0x1F0, kMenuTail = 0x1F4, kMenuFree = 0x1F8, kMenuCount = 0x1FC, kMenuLast = 0x204,
                 kMenuVisible = 0x220, kMenuSorted = 0x240, kComboMenu = 0x4E8, kVtMarkForDeletion = 0x280, kVtInvalidateLayout = 0x210;
struct Node { FakeItem* item; int previous, next; };
constexpr int kMostNodes = 16;

struct FakeList {
    unsigned char combo[gameui_video::ComboBytes] = {};
    unsigned char menu[0x300] = {};
    void* comboVt[0x980 / 8] = {};
    void* menuVt[0x980 / 8] = {};
    void* itemVt[0x980 / 8] = {};
    Node nodes[kMostNodes] = {};
    std::vector<FakeItem*> items;   // every one made, deleted ones too
    int active = -1;                // the menu's id of the active item, kept over DeleteAllItems as stock's is
    int activations = 0;

    int& field(size_t offset) { return *reinterpret_cast<int*>(menu + offset); }
    FakeList()
    {
        using namespace gameui_video;
        comboVt[VtAddItem / 8] = reinterpret_cast<void*>(&Add);
        comboVt[VtActivateItem / 8] = reinterpret_cast<void*>(&Activate);
        menuVt[kVtInvalidateLayout / 8] = reinterpret_cast<void*>(&StubCall);
        itemVt[kVtMarkForDeletion / 8] = reinterpret_cast<void*>(&MarkDeleted);
        *reinterpret_cast<void***>(combo) = comboVt;
        *reinterpret_cast<void**>(combo + kComboMenu) = menu;
        *reinterpret_cast<void***>(menu) = menuVt;
        *reinterpret_cast<Node**>(menu + kMenuNodes) = nodes;
        field(kMenuHead) = field(kMenuTail) = field(kMenuFree) = field(kMenuLast) = -1;
    }
    ~FakeList() { for (FakeItem* item : items) delete item; }
    static FakeList& Of(void* combo) { return *reinterpret_cast<FakeList*>(combo); }
    static void MarkDeleted(FakeItem* item) { item->deleted = true; }
    // AddToTail: a free node first, as CUtlLinkedList does, so that ids are used again.
    static int Add(void* combo, const char*, void* data)
    {
        FakeList& list = Of(combo);
        int id = list.field(kMenuFree);
        if (id >= 0) list.field(kMenuFree) = list.nodes[id].next == id ? -1 : list.nodes[id].next;
        else id = ++list.field(kMenuLast);
        if (id >= kMostNodes) { printf("  the stand-in list is full\n"); ExitProcess(1); }
        const int tail = list.field(kMenuTail);
        list.items.push_back(new FakeItem{ list.itemVt, *static_cast<int*>(data), false });
        list.nodes[id] = { list.items.back(), tail, -1 };
        (tail >= 0 ? list.nodes[tail].next : list.field(kMenuHead)) = id;
        list.field(kMenuTail) = id;
        list.field(kMenuCount)++;
        list.field(kMenuSorted)++;
        return id;
    }
    static void Activate(void* combo, int id) { Of(combo).active = id; Of(combo).activations++; }
    static void* ActiveData(void* combo)
    {
        FakeList& list = Of(combo);
        for (int id = list.field(kMenuHead); id >= 0; id = list.nodes[id].next)
            if (id == list.active) return &list.nodes[id].item->packed;
        return nullptr;
    }
    int live() const { int count = 0; for (const FakeItem* item : items) count += !item->deleted; return count; }
};
static_assert(offsetof(FakeList, combo) == 0);

void* FakeKvNew(size_t) { static int data; return &data; }
void* FakeKvCtor(void* self, const char*, const char*, int value) { *static_cast<int*>(self) = value; return self; }
int FakeKvGetInt(void* data, const char*, int) { return *static_cast<int*>(data); }

constexpr const char* kMethodNames[] = { "None", "SMAA", "TAA", "DLAA", "FSR" };
enum Method { None, Smaa, Taa, Dlaa, Fsr, MethodCount };
unsigned g_available;
int g_running;

// The method the page has chosen, or -1; also -1 when the choice is not one the renderer offers.
int Chosen()
{
    const gameui_video::Page& page = gameui_video::g_state.page;
    const int choice = gameui_video::ActiveChoice(page.aaCombo);
    if (choice < 0 || choice >= static_cast<int>(page.aaChoices.size())) return -1;
    const int method = page.aaChoices[choice].method;
    return g_available >> method & 1 ? method : -1;
}

void AaListTests()
{
    using namespace gameui_video;
    printf("the anti-aliasing list\n");
    if (!Redirect(RvaKvNew, &FakeKvNew) || !Redirect(RvaKvCtor, &FakeKvCtor) || !Redirect(RvaKvGetInt, &FakeKvGetInt) ||
        !Redirect(RvaKvDelete, &StubCall) || !Redirect(RvaActiveUserData, &FakeList::ActiveData)) {
        Check(false, "the stand-ins are in place");
        return;
    }
    g_state.graphics.aaMethodCount = [] { return static_cast<int>(MethodCount); };
    g_state.graphics.aaMethodName = [](int method) { return kMethodNames[method]; };
    g_state.graphics.aaMethodCost = [](int) { return 1; };
    g_state.graphics.aaMethodAvailable = [](int method) { return (g_available >> method & 1) != 0; };
    g_state.graphics.setAaMethod = [](int method) { g_running = method; };
    g_state.graphics.getAaMethod = [] { return g_running; };

    constexpr unsigned all = (1u << MethodCount) - 1, noDlaa = all & ~(1u << Dlaa);
    // Opens a page while `running` runs, has the player choose `picked`, then changes the methods and looks again.
    const auto change = [&](FakeList& list, unsigned before, int running, int picked, unsigned after, int runningAfter) {
        g_available = before;
        g_running = running;
        g_state.page = Page{};
        g_state.page.aaCombo = list.combo;
        FillAaList(g_state.page);
        ActivateItem(list.combo, g_state.page.aaItemIds[FindAaChoice(g_state.page, picked)]);
        g_available = after;
        g_running = runningAfter;
        RefreshAaList(g_state.page);
    };
    {
        FakeList list;
        change(list, all, Smaa, Fsr, all, Smaa);
        Check(list.items.size() == MethodCount && list.activations == 1 && Chosen() == Fsr, "no change: the list is not touched");
    }
    {
        FakeList list;
        change(list, all, Dlaa, Dlaa, noDlaa, Smaa);
        Check(list.live() == MethodCount - 1 && list.field(kMenuCount) == MethodCount - 1 && list.field(kMenuSorted) == MethodCount - 1,
              "a refused method leaves the list, and the old items are deleted");
        Check(FindAaChoice(g_state.page, Dlaa) < 0 && Chosen() == Smaa, "refused while chosen: the page shows the method that runs");
        const size_t made = list.items.size();
        RefreshAaList(g_state.page);
        Check(list.items.size() == made, "and the list is filled once");
    }
    bool kept = true;
    for (int picked = 0; picked < MethodCount; picked++) {
        if (picked == Dlaa) continue;
        FakeList list;
        change(list, all, Dlaa, picked, noDlaa, Smaa);
        kept = kept && Chosen() == picked;
    }
    Check(kept, "an unsaved choice of any other method stays chosen");
    {
        FakeList list;
        change(list, all, Dlaa, Dlaa, noDlaa, Dlaa);
        Check(Chosen() == Smaa, "the renderer still naming the refused method: the page shows SMAA");
    }
    {
        FakeList list;
        change(list, noDlaa, Taa, Taa, all, Taa);
        Check(list.live() == MethodCount && FindAaChoice(g_state.page, Dlaa) >= 0 && Chosen() == Taa, "a method that is there again is offered again");
    }
}

// ---- the generated frames row
std::string ItemTexts;      // of the items added since it was cleared, each in brackets
int AddNamed(void* combo, const char* text, void* data)
{
    ItemTexts += std::string("[") + text + "]";
    return FakeList::Add(combo, text, data);
}

void GenerationTests()
{
    using namespace gameui_video;
    printf("the generated frames row\n");
    const g64gfx::RendererGraphics found = g64gfx::ResolveRendererGraphics(GetModuleHandleW(nullptr));
    renderer::draws = false;
    Check(found.setFrameGeneration && found.frameGenerationState && !found.hasFrameGeneration(), "another material system draws: the row is left out");
    renderer::draws = true;
    Check(found.hasFrameGeneration(), "ours draws: it is there");
    Check(!g64gfx::ResolveRendererGraphics(GetModuleHandleW(L"kernel32.dll")).hasFrameGeneration(), "a renderer without the calls: left out");

    wchar_t folder[MAX_PATH], file[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, folder) || !GetTempFileNameW(folder, L"g64", 0, file)) { Check(false, "a file for the options"); return; }
    g_state.optionsFile = file;
    gtl::WriteOptions(file, { { "gfx_frame_generation", false }, { "gfx_ssao", true } });
    const auto written = [&] { return OptionOn(gtl::ReadOptions(file), "gfx_frame_generation"); };

    FakeList aa, row;
    row.comboVt[VtAddItem / 8] = reinterpret_cast<void*>(&AddNamed);
    g_state.graphics = found;
    const auto open = [&](uint32_t available, uint32_t hz, uint32_t chain, uint32_t chosen) {
        renderer::state = { available, chosen, chain, 0, hz, 0, "" };
        renderer::calls = 0;
        ItemTexts.clear();
        g_state.page = Page{};
        g_state.page.aaCombo = aa.combo;
        g_state.page.generationCombo = row.combo;
        At<ComboRemoveAllFn>(RvaComboRemoveAll)(row.combo);
        FillGenerationList(g_state.page, OfferOf(GenerationState()));
        ShowCurrent(g_state.page);
    };
    const auto choose = [&](bool on) { ActivateItem(row.combo, g_state.page.generationItemIds[on]); };

    open(1, 144, 1, 0);
    Check(ItemTexts == "[Off][On (smoother, adds delay)]" && ActiveChoice(row.combo) == 0, "AMD's swap chain: off and on, off shown");
    choose(true);
    Check(!renderer::state.chosen && !written(), "a choice does nothing before OK");
    ApplyPage(g_state.page);
    Check(renderer::state.chosen && written() && OptionOn(gtl::ReadOptions(file), "gfx_ssao"), "OK turns it on and writes the option, and no other changes");
    open(1, 0, 1, 1);
    Check(ActiveChoice(row.combo) == 1, "an unknown refresh rate stands in nobody's way, and on is shown as on");
    choose(false);
    ApplyPage(g_state.page);
    Check(!renderer::state.chosen && !written(), "off again");

    open(1, 100, 0, 0);
    Check(ItemTexts == "[Off][On after restart (adds delay)]", "the system's swap chain: on says that it waits for a restart");
    choose(true);
    ApplyPage(g_state.page);
    Check(written(), "and is written for it");

    for (const auto& [available, hz, text] : { std::tuple(0u, 144u, "[Not available]"), std::tuple(1u, 60u, "[Needs a 100 Hz monitor]") }) {
        open(available, hz, 1, 1);
        const bool said = ItemTexts == text && ActiveChoice(row.combo) == 0;
        ApplyPage(g_state.page);
        Check(said && !renderer::calls && written(), "not usable: one entry with the reason, and OK leaves the option alone");
    }

    open(1, 144, 1, 0);
    choose(true);
    ItemTexts.clear();
    RefreshGenerationList(g_state.page);
    Check(ItemTexts.empty(), "nothing changed: the list is not touched");
    renderer::state.refreshHz = 60;
    RefreshGenerationList(g_state.page);
    Check(ItemTexts == "[Needs a 100 Hz monitor]" && ActiveChoice(row.combo) == 0, "the window moved to a slow monitor: the row says so");
    renderer::state.refreshHz = 144;
    renderer::state.chosen = 1;
    RefreshGenerationList(g_state.page);
    Check(ActiveChoice(row.combo) == 1, "back on the fast one it shows the option as set");
    DeleteFileW(file);
}

}   // namespace

int main()
{
    using namespace gameui_video;
    const HMODULE module = LoadLibraryExW(kGameUiPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!module) { printf("GameUI.dll not found, error %lu\n", GetLastError()); return 1; }
    auto* ui = reinterpret_cast<unsigned char*>(module);
    g_state.ui = ui;

    printf("the installed GameUI.dll\n");
    Check(!gameui_video::Check(ui), "the page's functions are the known ones");
    Check(!CheckSlider(ui), "the slider's functions and table are the known ones");
    bool refused = true;
    for (const Code& code : KnownSliderCode) refused = refused && ChangeRefused(ui + code.rva, &CheckSlider, ui);
    Check(refused, "a changed byte in each slider function is refused");
    refused = true;
    for (const VtSlot& slot : KnownSliderSlots) refused = refused && ChangeRefused(ui + RvaSliderVt + slot.offset, &CheckSlider, ui);
    Check(refused, "a changed slot in the slider's table is refused");
    if (g_failures) return 1;

    printf("the slider's steps\n");
    MakeSliderVtable(g_state.sliderVt, ui);
    BareSlider slider;
    bool clamped = true, kept = true, ordered = true, stockLosesOne = false;
    for (g_trackWide = 50; g_trackWide <= 200; g_trackWide++) {
        slider.set(-3);
        clamped = clamped && slider.value() == 0;
        slider.set(farview::StepCount + 3);
        clamped = clamped && slider.value() == kLastStep;
        for (int step = 0; step <= kLastStep; step++) {
            slider.set(step);
            const int x = slider.nobX();
            stockLosesOne = stockLosesOne || At<SliderEstimateFn>(RvaSliderEstimate)(slider.bytes, x, 0) != step;
            slider.dragTo(x);
            kept = kept && slider.value() == step;
        }
        slider.set(0);
        int previous = 0;
        for (int x = 0; x <= g_trackWide; x++) {
            slider.dragTo(x);
            ordered = ordered && slider.value() >= previous && slider.value() <= previous + 1;
            previous = slider.value();
        }
        ordered = ordered && previous == kLastStep;
    }
    Check(clamped, "a value outside the steps goes to the nearest end");
    Check(kept, "a nob touched and not moved keeps its step, at every width from 50 to 200 pixels");
    Check(stockLosesOne, "which stock's rounding down does not do");
    Check(ordered, "dragging from end to end passes every step in order");

    AaListTests();
    GenerationTests();

    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
