// Offline test of the render distance slider in the Advanced video options (gameui_video.h): videooptionstest.exe
//  1. the installed GameUI.dll, mapped without running any of its start-up code: the checks accept the known build and refuse a
//     changed byte in the slider's functions and a changed slot in its table;
//  2. GameUI's own slider functions run on a slider without a window (the calls into the rest of vgui are stubs): from the place
//     the slider gives its nob for a step, the nob's place gives that step back, and dragging reaches every step in order.
#include <windows.h>

#include <cstdio>

#include "gameui_video.h"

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

    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
