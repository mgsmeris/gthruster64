// The game's Advanced video options (GameUI.dll's COptionsSubVideoAdvancedDlg) with our renderer's choices, when the game draws
// through it (g64render.dll). With the stock renderer nothing here is installed and the page is exactly stock.
//
// What changes on the page:
//   - The anti-aliasing list shows the renderer's methods (Sa12AaMethod*), each on a background coloured by its cost: green
//     light, yellow moderate, orange noticeable, red heavy. The stock list stays on the page, hidden, at "None": the stock
//     code still writes mat_antialias from it, and the renderer's method is set through its own call.
//   - New rows below the stock ones: HDR output (only when the screen supports it), generated frames (only under our material system;
//     where they cannot be used the list has one entry, which says why), render scale (kRenderScales), render distance
//     (a slider over farview::Steps with its choice shown beside it; a list when the slider's code is not the known one), finer
//     mip levels, ambient occlusion, soft shadow edges, flashlight shadow size, the filmic tone curve and reversed depth. The
//     controls under the stock rows (DirectX level, buttons) move down to make room and the dialog grows by as much.
//   - A method the renderer refuses while the page exists (a module that turns out not to start) leaves the list, and the page
//     then shows the method that runs in its place if it was the one chosen (RefreshAaList). Other choices stay as they are.
//   - OK applies them at once (reversed depth at the next start, as the device is made with it) and writes them to
//     gthruster-options.txt, which the launcher reads too: gfx_aa with gfx_aa_method, gfx_hdr_output, gfx_frame_generation,
//     gfx_render_scale and the gfx_ switches. Generated frames wait for the next start where the window has the system's swap
//     chain; the row says so.
//
// GameUI.dll (x64, image size 203000h, time stamp 6B11EB83), its statically linked vgui_controls:
//   COptionsSubVideoAdvancedDlg vtable 138E20: slot 0x778 Activate (1A390; the base Activate, then OnResetData unless the
//   dialog holds unapplied changes), 0x8D0 ApplyChanges (1A410; returns at once unless byte +2EF, set by OK, is set; writes
//   every setting as "<convar> <value>" through IVEngineClient::ClientCmd_Unrestricted), 0x8D8 OnResetData (1BA30; reads the
//   convars into the lists), 0x320 OnThink (9E950, Frame's; every frame while the dialog is visible). Fields: +308 the
//   anti-aliasing ComboBox, the other lists from +2F8 to +360.
//   vgui: ComboBox ctor 928E0 (this, parent, name, lines, allowEdit, most-derived flag), 548h bytes; its menu at +4E8; AddItem
//   vtable 0x900 (text, KeyValues* copied); ActivateItem 0x950; GetActiveItemUserData 934B0; RemoveAll 93EE0, which is a jump to
//   its menu's DeleteAllItems (B84F0: marks the items for deletion and empties the lists, but keeps the id of the active item).
//   Label ctor 82DF0 (this, parent, name, text, most-derived flag), 230h bytes. Panel::FindChildByName 6E010. operator new
//   263E0. KeyValues operator new 600C0, ctor (name, key, int) 5FF60, GetInt 60860, deleteThis 63F50. MenuItem vtable 160B38:
//   slot 88 ApplySchemeSettings (BBC30), which sets the scheme's Menu colours through Button::SetDefaultColor (vtable 0x870) and
//   SetArmedColor (0x878); its user data at +2D8.
//   IPanel (vgui2.dll VGUI_Panel009) has the virtual destructor first, so its slots are the public
//   header's plus one (FindChildByName calls GetChildCount at 0x88, GetChild at 0x90, GetPanel at 0x1B8).
//   vgui::Slider ctor 88DC0 (this, parent, name, most-derived flag), 238h bytes (its build factory, 893D0), vtable 14D4A8 with 237
//   slots, the ones of the public Slider.h from 0x6A0 on in its order: SetValue (value, send the change message), GetValue 0x6A8,
//   SetRange 0x6B0, SetNumTicks 0x6E0, EstimateValueAtPos 0x6F0, GetTrackRect 0x738. Fields: +1DC the range, +1EC the value, +208
//   the nob's width (float). The mouse and key handlers reach all of these through the vtable. EstimateValueAtPos rounds down, which
//   loses a step whenever the nob's whole pixel lies just before the step's place: nothing over a range of a hundred, a jump back at
//   the first touch over seven. Our slider therefore has a vtable of its own, stock's with two slots replaced (SliderEstimate, which
//   takes the nearest step, and SliderSetValue, which shows the choice). Label::SetText (const char*) 854B0 is Label's slot 0x6A8.
#pragma once
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "farview.h"
#include "launcher/launcher_core.h"
#include "render/graphics_api.h"

namespace gameui_video {

// ---- GameUI.dll
constexpr DWORD kImageSize = 0x203000, kTimeStamp = 0x6B11EB83;
constexpr size_t RvaDialogVt = 0x138E20, RvaActivate = 0x1A390, RvaApplyChanges = 0x1A410, RvaResetData = 0x1BA30;
constexpr size_t SlotActivate = 0x778 / 8, SlotApplyChanges = 0x8D0 / 8, SlotResetData = 0x8D8 / 8;
constexpr size_t RvaThink = 0x9E950, SlotThink = 0x320 / 8;
constexpr size_t RvaMenuItemVt = 0x160B38, RvaMenuItemScheme = 0xBBC30, SlotMenuItemScheme = 88;
constexpr size_t RvaOperatorNew = 0x263E0, RvaComboCtor = 0x928E0, RvaLabelCtor = 0x82DF0, RvaFindChild = 0x6E010, RvaActiveUserData = 0x934B0;
constexpr size_t RvaComboRemoveAll = 0x93EE0, RvaMenuDeleteAll = 0xB84F0;
constexpr size_t RvaKvNew = 0x600C0, RvaKvCtor = 0x5FF60, RvaKvGetInt = 0x60860, RvaKvDelete = 0x63F50;
constexpr size_t ComboBytes = 0x548, LabelBytes = 0x230, KeyValuesBytes = 0x40;
constexpr size_t VtAddItem = 0x900, VtActivateItem = 0x950, VtSetDefaultColor = 0x870, VtSetArmedColor = 0x878;
constexpr size_t FieldUseChanges = 0x2EF, FieldAaCombo = 0x308, FieldMenuItemUserData = 0x2D8;
// Panel: the offset from its pin corner (int16 x at +D8, y at +DA; Panel::GetPinOffset 6FEA0 reads them), set from the resource
// file's xpos and ypos. EditablePanel::OnSizeChanged (9A5A0) puts every child back at its pin offset when the dialog's size
// changes, so a control placed in code keeps its place only with the offset set to it.
constexpr size_t RvaGetPinOffset = 0x6FEA0, FieldPinX = 0xD8, FieldPinY = 0xDA;

// The first bytes of each function the hooks replace or call, as the known build has them.
struct Code { size_t rva; unsigned char bytes[12]; };
inline const Code KnownCode[] = {
    { RvaActivate, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xE8, 0xF2, 0x1F } },
    { RvaApplyChanges, { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x78, 0x18, 0x55, 0x48, 0x8D, 0x68, 0xC8 } },
    { RvaResetData, { 0x48, 0x8B, 0xC4, 0x55, 0x53, 0x41, 0x56, 0x48, 0x8D, 0xA8, 0xF8, 0xFE } },
    { RvaMenuItemScheme, { 0x40, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30 } },
    { RvaComboCtor, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89 } },
    { RvaLabelCtor, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89 } },
    { RvaFindChild, { 0x40, 0x53, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83 } },
    { RvaActiveUserData, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x89 } },
    { RvaComboRemoveAll, { 0x48, 0x8B, 0x89, 0xE8, 0x04, 0x00, 0x00, 0xE9, 0x04, 0x46, 0x02, 0x00 } },
    { RvaMenuDeleteAll, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89 } },
    { RvaThink, { 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B } },
    { RvaKvNew, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xFF, 0x15, 0x29 } },
    { RvaKvCtor, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48 } },
    { RvaKvGetInt, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x41, 0x8B, 0xD8, 0x45, 0x33, 0xC0 } },
    { RvaKvDelete, { 0x48, 0x85, 0xC9, 0x74, 0x25, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B } },
    { RvaGetPinOffset, { 0x0F, 0xBF, 0x81, 0xD8, 0x00, 0x00, 0x00, 0x89, 0x02, 0x0F, 0xBF, 0x81 } },
    { RvaOperatorNew, { 0x48, 0x8B, 0x05, 0x31, 0x40, 0x10, 0x00, 0x48, 0x8B, 0xD1, 0x48, 0x8B } },
};

// vgui::Slider (see above): checked apart, since the render distance falls back to a list without it.
constexpr size_t RvaSliderVt = 0x14D4A8, SliderSlots = 237, SliderBytes = 0x238, FieldSliderNobWidth = 0x208;
constexpr size_t RvaSliderCtor = 0x88DC0, RvaSliderSetValue = 0x8A720, RvaSliderEstimate = 0x897D0, RvaLabelSetText = 0x854B0;
constexpr size_t VtSliderSetValue = 0x6A0, VtSliderGetValue = 0x6A8, VtSliderSetRange = 0x6B0, VtSliderSetNumTicks = 0x6E0,
                 VtSliderEstimate = 0x6F0, VtSliderTrackRect = 0x738;
inline const Code KnownSliderCode[] = {
    { RvaSliderCtor, { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48 } },
    { RvaSliderSetValue, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48 } },
    { 0x89AF0, { 0x8B, 0x81, 0xEC, 0x01, 0x00, 0x00, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC } },              // GetValue
    { 0x8A500, { 0x8B, 0x81, 0xEC, 0x01, 0x00, 0x00, 0x45, 0x8B, 0xC8, 0x89, 0x91, 0xDC } },              // SetRange
    { 0x8A4F0, { 0x89, 0x91, 0x30, 0x02, 0x00, 0x00, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC } },              // SetNumTicks
    { RvaSliderEstimate, { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B } },
    { 0x89A80, { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC } },              // GetTrackRect
    { 0x893D0, { 0x48, 0x83, 0xEC, 0x28, 0xB9, 0x38, 0x02, 0x00, 0x00, 0xE8, 0x02, 0xD0 } },              // the factory: 238h bytes
    { RvaLabelSetText, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48 } },
};
struct VtSlot { size_t offset, rva; };
inline const VtSlot KnownSliderSlots[] = {
    { VtSliderSetValue, RvaSliderSetValue }, { VtSliderGetValue, 0x89AF0 }, { VtSliderSetRange, 0x8A500 },
    { VtSliderSetNumTicks, 0x8A4F0 }, { VtSliderEstimate, RvaSliderEstimate }, { VtSliderTrackRect, 0x89A80 },
};

// ---- IPanel slots (vgui2.dll)
constexpr size_t IpSetPos = 2, IpGetPos = 3, IpSetSize = 4, IpGetSize = 5, IpSetVisible = 14;

// ---- the page
constexpr const char* kAaComboName = "G64AntialiasingMode";
constexpr const char* kItemKey = "g64item";
constexpr int kListLines = 12;
constexpr int kLabelGap = 4;                           // between a new label and the next column
constexpr uint32_t kItemTextColour = 0xFFEBEBEB;       // Color(235, 235, 235): the menu's text, readable on every cost colour
// Background of a menu item by cost (Color as the vgui code passes it: r | g << 8 | b << 16 | a << 24), and when armed.
constexpr uint32_t kCostColour[4] = { 0xFF286E28, 0xFF1E7882, 0xFF195596, 0xFF23238C };
constexpr uint32_t kCostArmedColour[4] = { 0xFF3C963C, 0xFF2DA0AF, 0xFF2873C3, 0xFF3737B9 };
constexpr int kNoCost = -1;
constexpr uint64_t kRendererCheckMs = 250;             // how often the open page asks the renderer what it offers

using ComboCtorFn = void* (*)(void* self, void* parent, const char* name, int lines, bool allowEdit, int mostDerived);
using LabelCtorFn = void* (*)(void* self, void* parent, const char* name, const char* text, int mostDerived);
using SliderCtorFn = void* (*)(void* self, void* parent, const char* name, int mostDerived);
using SliderSetValueFn = void (*)(void* slider, int value, bool sendMessage);
using SliderEstimateFn = int (*)(void* slider, int x, int y);
using LabelSetTextFn = void (*)(void* label, const char* text);
using AllocFn = void* (*)(size_t bytes);
using KvCtorFn = void* (*)(void* self, const char* name, const char* key, int value);
using KvGetIntFn = int (*)(void* keyValues, const char* key, int fallback);
using KvDeleteFn = void (*)(void* keyValues);
using FindChildFn = void* (*)(void* panel, const char* name, bool recurse);
using ActiveUserDataFn = void* (*)(void* combo);
using ComboRemoveAllFn = void (*)(void* combo);
using DialogFn = void (*)(void* dialog);
using SchemeFn = void (*)(void* panel, void* scheme);

// A menu item's user data: the choice it stands for and, for the anti-aliasing list, its cost (kNoCost: no colour).
constexpr int PackItem(int choice, int cost) { return choice | ((cost + 1) << 8); }
constexpr int ItemChoice(int packed) { return packed & 0xFF; }
constexpr int ItemCost(int packed) { return (packed >> 8) - 1; }

// The render scale row: per cent of the width and height the 3D scene is drawn at (gfx_render_scale).
struct RenderScale {
    int percent;
    const char* name;
};
inline const RenderScale kRenderScales[] = { { 100, "Native" }, { 77, "77 %" }, { 67, "67 %" }, { 59, "59 %" }, { 50, "50 %" } };
constexpr int kRenderScaleCount = static_cast<int>(sizeof kRenderScales / sizeof kRenderScales[0]);
// The choice nearest to a value of the options file; none or 0 is native.
inline int NearestRenderScale(int percent)
{
    int nearest = 0;
    if (percent <= 0) return nearest;
    for (int i = 1; i < kRenderScaleCount; i++)
        if (abs(kRenderScales[i].percent - percent) < abs(kRenderScales[nearest].percent - percent)) nearest = i;
    return nearest;
}

// What the generated frames row can offer now.
enum class GenerationOffer { NotAvailable, SlowMonitor, AfterRestart, AtOnce };
constexpr uint32_t kGenerationLeastHz = 100;           // half of the pictures are the game's own, so a slower monitor would hold it under 50 fps
inline GenerationOffer OfferOf(const G64FrameGenerationState& state)
{
    if (!state.available) return GenerationOffer::NotAvailable;
    if (state.refreshHz && state.refreshHz < kGenerationLeastHz) return GenerationOffer::SlowMonitor;
    return state.chain ? GenerationOffer::AtOnce : GenerationOffer::AfterRestart;
}
constexpr bool CanChoose(GenerationOffer offer) { return offer == GenerationOffer::AfterRestart || offer == GenerationOffer::AtOnce; }

// One extra row: an options-file switch with two choices.
struct SwitchRow {
    const char* key;
    const char* label;
    const char* off;
    const char* on;
};
// In the order they are laid out, after HDR output.
inline const SwitchRow kSwitchRows[] = {
    { "gfx_mip_bias", "Finer mip levels", "#gameui_disabled", "#gameui_enabled" },
    { "gfx_ssao", "Ambient occlusion", "#gameui_disabled", "#gameui_enabled" },
    { "gfx_soft_shadows", "Soft shadow edges", "#gameui_disabled", "#gameui_enabled" },
    { "gfx_shadow_res", "Flashlight shadows", "Default", "2048 pixels" },
    { "gfx_hdr_tonemap", "Filmic HDR curve", "#gameui_disabled", "#gameui_enabled" },
    { "gfx_reversed_z", "Reversed depth (restart)", "#gameui_disabled", "#gameui_enabled" },
};
constexpr size_t kSwitchCount = sizeof kSwitchRows / sizeof kSwitchRows[0];

// A choice of the anti-aliasing list: a renderer method, or (renderer without the method calls) gfx_aa off or on.
struct AaChoice {
    std::string name;
    int method;   // the renderer's index, or -1 for the switch alone
    bool on;      // gfx_aa
    int cost;
};

struct Page {
    void* dialog = nullptr;     // the dialog extended, checked by its anti-aliasing list being found in it again
    void* stockAaCombo = nullptr;
    void* aaCombo = nullptr;
    void* hdrCombo = nullptr;
    void* generationCombo = nullptr;
    GenerationOffer generationOffer = GenerationOffer::NotAvailable;
    int generationItemIds[2] = {};   // off and on; where CanChoose is false the first is the only one and says why
    void* scaleCombo = nullptr;      // render scale: kRenderScales
    int scaleItemIds[kRenderScaleCount] = {};
    void* distanceSlider = nullptr;  // render distance: the index of farview::Steps
    void* distanceText = nullptr;    // the label beside the slider, showing the choice
    void* distanceCombo = nullptr;   // in place of the slider when that is not the known one: the same steps, coloured by cost
    int distanceItemIds[farview::StepCount] = {};
    void* switchCombos[kSwitchCount] = {};
    std::vector<AaChoice> aaChoices;
    std::vector<int> aaItemIds;
    uint64_t aaAvailable = 0;        // AvailableAaMethods when the list was filled
    uint64_t rendererCheckedAt = 0;  // GetTickCount64 of OnThink's last look
    int hdrItemIds[2] = {};
    int switchItemIds[kSwitchCount][2] = {};
    // Controls below the stock rows: their y in the resource file's layout, kept so that a layout that is applied again
    // (a new scheme) moves them from where it put them.
    struct Moved { void* panel; int stockY; };
    std::vector<Moved> moved;
    void* dialogVPanel = nullptr;
    int stockTall = 0, extraTall = 0;
};

struct State {
    unsigned char* ui = nullptr;
    void* ipanel = nullptr;
    void* sliderVt[1 + SliderSlots] = {};   // our slider's vtable after its type information; empty: no slider
    g64gfx::RendererGraphics graphics;
    std::wstring optionsFile;
    bool reversedDepthRunning = false;   // as the device was made: the running value passed back on every quality change
    void (*log)(const char* format, ...) = nullptr;
    void (*setViewDistance)(int step) = nullptr;   // the module's (gthruster64_dll.cpp), applied at once
    DialogFn origActivate = nullptr, origApplyChanges = nullptr, origResetData = nullptr, origThink = nullptr;
    SchemeFn origMenuItemScheme = nullptr;
    Page page;
    void* refusedDialog = nullptr;       // a dialog whose layout was not the known one: not looked at again
    struct Slot { void** at; void* stock; void* hook; };
    Slot slots[5] = {};
};
inline State g_state;

template <class F> F At(size_t rva) { return reinterpret_cast<F>(g_state.ui + rva); }
template <class F> F Virtual(void* object, size_t offset) { return reinterpret_cast<F>((*static_cast<void***>(object))[offset / 8]); }
template <class F> F PanelCall(size_t slot) { return reinterpret_cast<F>((*static_cast<void***>(g_state.ipanel))[slot]); }

inline void* VPanel(void* panel) { return Virtual<void* (*)(void*)>(panel, 0)(panel); }
inline void GetPos(void* panel, int& x, int& y) { PanelCall<void (*)(void*, void*, int&, int&)>(IpGetPos)(g_state.ipanel, VPanel(panel), x, y); }
inline void SetPos(void* vpanel, int x, int y) { PanelCall<void (*)(void*, void*, int, int)>(IpSetPos)(g_state.ipanel, vpanel, x, y); }
// Moves a child of the dialog and makes the place its pin offset, so that a later size change of the dialog keeps it there.
inline void Place(void* panel, int x, int y)
{
    SetPos(VPanel(panel), x, y);
    auto* bytes = static_cast<unsigned char*>(panel);
    *reinterpret_cast<int16_t*>(bytes + FieldPinX) = static_cast<int16_t>(x);
    *reinterpret_cast<int16_t*>(bytes + FieldPinY) = static_cast<int16_t>(y);
}
inline void GetSize(void* vpanel, int& wide, int& tall) { PanelCall<void (*)(void*, void*, int&, int&)>(IpGetSize)(g_state.ipanel, vpanel, wide, tall); }
inline void SetSize(void* vpanel, int wide, int tall) { PanelCall<void (*)(void*, void*, int, int)>(IpSetSize)(g_state.ipanel, vpanel, wide, tall); }
inline void SetVisible(void* panel, bool visible) { PanelCall<void (*)(void*, void*, bool)>(IpSetVisible)(g_state.ipanel, VPanel(panel), visible); }
inline void* FindChild(void* panel, const char* name) { return At<FindChildFn>(RvaFindChild)(panel, name, false); }

// Adds an item whose user data carries `packed`; the list copies the data.
inline int AddItem(void* combo, const char* text, int packed)
{
    void* data = At<AllocFn>(RvaKvNew)(KeyValuesBytes);
    if (!data) return -1;
    At<KvCtorFn>(RvaKvCtor)(data, "data", kItemKey, packed);
    const int id = Virtual<int (*)(void*, const char*, void*)>(combo, VtAddItem)(combo, text, data);
    At<KvDeleteFn>(RvaKvDelete)(data);
    return id;
}
inline void ActivateItem(void* combo, int id) { Virtual<void (*)(void*, int)>(combo, VtActivateItem)(combo, id); }
// The choice of the combo's active item, or -1.
inline int ActiveChoice(void* combo)
{
    void* data = At<ActiveUserDataFn>(RvaActiveUserData)(combo);
    const int packed = data ? At<KvGetIntFn>(RvaKvGetInt)(data, kItemKey, -1) : -1;
    return packed < 0 ? -1 : ItemChoice(packed);
}

inline void* NewCombo(void* dialog, const char* name)
{
    void* memory = At<AllocFn>(RvaOperatorNew)(ComboBytes);
    return memory ? At<ComboCtorFn>(RvaComboCtor)(memory, dialog, name, kListLines, false, 1) : nullptr;
}
inline void* NewLabel(void* dialog, const char* name, const char* text)
{
    void* memory = At<AllocFn>(RvaOperatorNew)(LabelBytes);
    return memory ? At<LabelCtorFn>(RvaLabelCtor)(memory, dialog, name, text, 1) : nullptr;
}

// ---- the render distance slider
inline void ShowDistanceText(int step)
{
    if (void* label = g_state.page.distanceText) At<LabelSetTextFn>(RvaLabelSetText)(label, farview::Steps[std::clamp(step, 0, farview::StepCount - 1)].name);
}
inline int SliderValue(void* slider) { return Virtual<int (*)(void*)>(slider, VtSliderGetValue)(slider); }
inline void SliderSetValue(void* slider, int value, bool sendMessage)
{
    At<SliderSetValueFn>(RvaSliderSetValue)(slider, value, sendMessage);
    if (slider == g_state.page.distanceSlider) ShowDistanceText(SliderValue(slider));
}
// Half a step to the right of the nob's place, so that stock's rounding down gives the nearest step. SetValue clamps the result.
inline int SliderEstimate(void* slider, int x, int y)
{
    int trackX = 0, trackY = 0, trackWide = 0, trackTall = 0;
    Virtual<void (*)(void*, int&, int&, int&, int&)>(slider, VtSliderTrackRect)(slider, trackX, trackY, trackWide, trackTall);
    const float nobWide = *reinterpret_cast<const float*>(static_cast<const unsigned char*>(slider) + FieldSliderNobWidth);
    const float halfStep = (static_cast<float>(trackWide) - nobWide) / (2.0f * (farview::StepCount - 1));
    return At<SliderEstimateFn>(RvaSliderEstimate)(slider, x + static_cast<int>(halfStep), y);
}
// nullptr when vgui::Slider is the known one.
inline const char* CheckSlider(const unsigned char* ui)
{
    for (const Code& code : KnownSliderCode)
        if (memcmp(ui + code.rva, code.bytes, sizeof code.bytes)) return "a slider function differs from the known build";
    const auto vt = reinterpret_cast<const unsigned char* const*>(ui + RvaSliderVt);
    for (const VtSlot& slot : KnownSliderSlots)
        if (vt[slot.offset / 8] != ui + slot.rva) return "the slider's function table differs from the known build";
    return nullptr;
}
inline void MakeSliderVtable(void* (&table)[1 + SliderSlots], unsigned char* ui)
{
    memcpy(table, reinterpret_cast<void**>(ui + RvaSliderVt) - 1, sizeof table);
    table[1 + VtSliderSetValue / 8] = reinterpret_cast<void*>(&SliderSetValue);
    table[1 + VtSliderEstimate / 8] = reinterpret_cast<void*>(&SliderEstimate);
}
inline void* NewDistanceSlider(void* dialog, const char* name)
{
    if (!g_state.sliderVt[1]) return nullptr;
    void* memory = At<AllocFn>(RvaOperatorNew)(SliderBytes);
    void* slider = memory ? At<SliderCtorFn>(RvaSliderCtor)(memory, dialog, name, 1) : nullptr;
    if (!slider) return nullptr;
    *static_cast<void***>(slider) = g_state.sliderVt + 1;
    Virtual<void (*)(void*, int, int)>(slider, VtSliderSetRange)(slider, 0, farview::StepCount - 1);
    Virtual<void (*)(void*, int)>(slider, VtSliderSetNumTicks)(slider, farview::StepCount - 1);   // the gaps between the ticks
    return slider;
}

inline bool OptionOn(const std::vector<gtl::Option>& options, const char* key)
{
    for (const gtl::Option& option : options)
        if (option.key == key) return option.on;
    return false;
}

inline std::vector<AaChoice> AaChoices()
{
    std::vector<AaChoice> choices;
    const g64gfx::RendererGraphics& graphics = g_state.graphics;
    if (graphics.hasAaMethods()) {
        const int count = graphics.aaMethodCount();
        for (int method = 0; method < count && choices.size() < 0xFF; ++method) {
            const char* name = graphics.aaMethodName(method);
            if (!name || !graphics.aaMethodAvailable(method)) continue;
            const int cost = graphics.aaMethodCost(method);
            choices.push_back({ name, method, _stricmp(name, g64gfx::kAaNone) != 0, cost < 0 ? 0 : (cost > 3 ? 3 : cost) });
        }
        if (!choices.empty()) return choices;
    }
    // A renderer without the method calls has the edge smoothing pass of gfx_aa alone.
    choices.push_back({ g64gfx::kAaNone, -1, false, static_cast<int>(g64gfx::AaCost::Light) });
    choices.push_back({ g64gfx::kAaDefault, -1, true, static_cast<int>(g64gfx::AaCost::Light) });
    return choices;
}

// Bit n: the renderer has not refused method n. 0 for a renderer without the method calls.
inline uint64_t AvailableAaMethods()
{
    const g64gfx::RendererGraphics& graphics = g_state.graphics;
    if (!graphics.hasAaMethods()) return 0;
    const int count = (std::min)(graphics.aaMethodCount(), 64);
    uint64_t available = 0;
    for (int method = 0; method < count; method++)
        if (graphics.aaMethodAvailable(method)) available |= 1ull << method;
    return available;
}

inline void FillAaList(Page& page)
{
    // Read before the choices: a method refused between the two makes the next check fill the list again.
    page.aaAvailable = AvailableAaMethods();
    page.aaChoices = AaChoices();
    page.aaItemIds.clear();
    for (size_t i = 0; i < page.aaChoices.size(); i++)
        page.aaItemIds.push_back(AddItem(page.aaCombo, page.aaChoices[i].name.c_str(), PackItem(static_cast<int>(i), page.aaChoices[i].cost)));
}

inline int FindAaChoice(const Page& page, int method)
{
    for (size_t i = 0; i < page.aaChoices.size(); i++)
        if (page.aaChoices[i].method == method) return static_cast<int>(i);
    return -1;
}

// Fills the anti-aliasing list again when the renderer's methods are not the ones it shows. The method chosen on the page, saved or
// not, stays chosen; one that is gone gives way to the method running now. Nothing else on the page is touched.
inline void RefreshAaList(Page& page)
{
    if (AvailableAaMethods() == page.aaAvailable) return;
    const int chosen = ActiveChoice(page.aaCombo);
    const int method = chosen >= 0 && chosen < static_cast<int>(page.aaChoices.size()) ? page.aaChoices[chosen].method : -1;
    At<ComboRemoveAllFn>(RvaComboRemoveAll)(page.aaCombo);
    FillAaList(page);
    const g64gfx::RendererGraphics& graphics = g_state.graphics;
    int show = method >= 0 ? FindAaChoice(page, method) : -1;
    if (show < 0) show = FindAaChoice(page, graphics.getAaMethod());
    if (show < 0) show = FindAaChoice(page, graphics.findAaMethod(g64gfx::kAaDefault));
    // Always one of the new items: the menu still holds the old active item's id, which a new item may have been given.
    ActivateItem(page.aaCombo, page.aaItemIds[show < 0 ? 0 : show]);
    if (g_state.log) g_state.log("video options: the anti-aliasing methods changed, %zu offered now", page.aaChoices.size());
}

inline G64FrameGenerationState GenerationState()
{
    G64FrameGenerationState state{};
    g_state.graphics.frameGenerationState(&state);
    return state;
}

inline void FillGenerationList(Page& page, GenerationOffer offer)
{
    page.generationOffer = offer;
    if (!CanChoose(offer)) {
        page.generationItemIds[0] = page.generationItemIds[1] =
            AddItem(page.generationCombo, offer == GenerationOffer::SlowMonitor ? "Needs a 100 Hz monitor" : "Not available", PackItem(0, kNoCost));
        return;
    }
    page.generationItemIds[0] = AddItem(page.generationCombo, "Off", PackItem(0, kNoCost));
    page.generationItemIds[1] = AddItem(page.generationCombo, offer == GenerationOffer::AtOnce ? "On (smoother, adds delay)" : "On after restart (adds delay)",
                                        PackItem(1, kNoCost));
}

// Fills the list again when what the row can offer has changed: the renderer was refused, or the window is on another monitor. A choice
// not saved yet stays.
inline void RefreshGenerationList(Page& page)
{
    if (!page.generationCombo) return;
    const G64FrameGenerationState state = GenerationState();
    const GenerationOffer offer = OfferOf(state);
    if (offer == page.generationOffer) return;
    const bool on = CanChoose(page.generationOffer) ? ActiveChoice(page.generationCombo) == 1 : state.chosen != 0;
    At<ComboRemoveAllFn>(RvaComboRemoveAll)(page.generationCombo);
    FillGenerationList(page, offer);
    ActivateItem(page.generationCombo, page.generationItemIds[on ? 1 : 0]);
}

// Puts the new rows and the moved controls where they belong. Run at every Activate and reset: a scheme change applies the
// resource file's layout again.
inline void Layout(Page& page)
{
    SetVisible(page.stockAaCombo, false);
    // The size first: a size change puts the dialog's children back at their pin offsets, which the moves below then match.
    int wide = 0, tall = 0;
    GetSize(page.dialogVPanel, wide, tall);
    if (tall < page.stockTall + page.extraTall) SetSize(page.dialogVPanel, wide, page.stockTall + page.extraTall);
    for (const Page::Moved& control : page.moved) {
        int x = 0, y = 0;
        GetPos(control.panel, x, y);
        Place(control.panel, x, control.stockY + page.extraTall);
    }
}

// Builds the page's additions once per dialog. False when the stock layout is not the known one (the page stays stock).
inline bool Extend(void* dialog)
{
    Page& page = g_state.page;
    void* stockAa = *reinterpret_cast<void**>(static_cast<unsigned char*>(dialog) + FieldAaCombo);
    void* modelDetail = FindChild(dialog, "ModelDetail");
    void* textureDetail = FindChild(dialog, "TextureDetail");
    void* shaderDetail = FindChild(dialog, "ShaderDetail");
    void* motionBlur = FindChild(dialog, "MotionBlur");
    void* hdr = FindChild(dialog, "HDR");
    void* modelLabel = FindChild(dialog, "Label3");
    void* divider = FindChild(dialog, "Divider1");
    if (!stockAa || !modelDetail || !textureDetail || !shaderDetail || !motionBlur || !hdr || !modelLabel || !divider) {
        if (g_state.log) g_state.log("video options: the Advanced dialog's layout is not the known one; left stock");
        return false;
    }
    page = Page{};
    page.dialog = dialog;
    page.dialogVPanel = VPanel(dialog);
    int stockWide = 0;
    GetSize(page.dialogVPanel, stockWide, page.stockTall);

    // The grid of the stock page: three columns, a row every `pitch`, the label `labelAbove` over its list.
    int column[3] = {}, y = 0, comboY = 0, labelY = 0, hdrY = 0, motionY = 0;
    GetPos(modelDetail, column[0], comboY);
    GetPos(textureDetail, column[1], y);
    GetPos(shaderDetail, column[2], y);
    GetPos(modelLabel, y, labelY);
    GetPos(hdr, y, hdrY);
    GetPos(motionBlur, y, motionY);
    int comboWide = 0, comboTall = 0;
    GetSize(VPanel(modelDetail), comboWide, comboTall);
    const int labelAbove = comboY - labelY, pitch = hdrY - motionY, labelWide = column[1] - column[0] - kLabelGap;
    if (labelAbove <= 0 || pitch <= comboTall) {
        if (g_state.log) g_state.log("video options: the Advanced dialog's grid is not the known one; left stock");
        return false;
    }

    // Our anti-aliasing list over the stock one, which stays hidden at "None".
    int aaX = 0, aaY = 0;
    GetPos(stockAa, aaX, aaY);
    page.aaCombo = NewCombo(dialog, kAaComboName);
    if (!page.aaCombo) return false;
    Place(page.aaCombo, aaX, aaY);
    SetSize(VPanel(page.aaCombo), comboWide, comboTall);
    page.stockAaCombo = stockAa;
    FillAaList(page);

    // The new rows: the two free cells beside the stock HDR list, then full rows under it.
    struct Cell { int x, comboY; };
    std::vector<Cell> cells = { { column[1], hdrY }, { column[2], hdrY } };
    for (int row = 1; cells.size() < kSwitchCount + 4; row++)
        for (int c = 0; c < 3; c++) cells.push_back({ column[c], hdrY + row * pitch });
    size_t cell = 0;
    char name[48];
    const auto place = [&](void* combo, const char* labelName, const char* text) {
        const Cell& at = cells[cell++];
        Place(combo, at.x, at.comboY);
        SetSize(VPanel(combo), comboWide, comboTall);
        if (void* label = NewLabel(dialog, labelName, text)) {
            Place(label, at.x, at.comboY - labelAbove);
            SetSize(VPanel(label), labelWide, comboTall);
        }
    };
    const g64gfx::RendererGraphics& graphics = g_state.graphics;
    if (graphics.hasHdrOutput() && graphics.hdrSupported()) {
        page.hdrCombo = NewCombo(dialog, "G64HdrOutput");
        if (page.hdrCombo) {
            place(page.hdrCombo, "G64HdrOutputLabel", "HDR output");
            page.hdrItemIds[0] = AddItem(page.hdrCombo, "#gameui_disabled", PackItem(0, kNoCost));
            page.hdrItemIds[1] = AddItem(page.hdrCombo, "#gameui_enabled", PackItem(1, kNoCost));
        }
    }
    if (graphics.hasFrameGeneration()) {
        page.generationCombo = NewCombo(dialog, "G64FrameGeneration");
        if (page.generationCombo) {
            place(page.generationCombo, "G64FrameGenerationLabel", "Generated frames (FSR)");
            FillGenerationList(page, OfferOf(GenerationState()));
        }
    }
    if (graphics.setRenderScale) {
        page.scaleCombo = NewCombo(dialog, "G64RenderScale");
        if (page.scaleCombo) {
            place(page.scaleCombo, "G64RenderScaleLabel", "Render scale");
            for (int i = 0; i < kRenderScaleCount; i++) page.scaleItemIds[i] = AddItem(page.scaleCombo, kRenderScales[i].name, PackItem(i, kNoCost));
        }
    }
    if (g_state.setViewDistance) {
        page.distanceSlider = NewDistanceSlider(dialog, "G64ViewDistance");
        if (page.distanceSlider) {
            const Cell at = cells[cell];
            place(page.distanceSlider, "G64ViewDistanceLabel", "Render distance");
            const int sliderWide = comboWide / 2, textX = sliderWide + kLabelGap;
            SetSize(VPanel(page.distanceSlider), sliderWide, comboTall);
            page.distanceText = NewLabel(dialog, "G64ViewDistanceText", farview::Steps[0].name);
            if (page.distanceText) {
                Place(page.distanceText, at.x + textX, at.comboY);
                SetSize(VPanel(page.distanceText), labelWide - textX, comboTall);
            }
        } else if ((page.distanceCombo = NewCombo(dialog, "G64ViewDistance")) != nullptr) {
            place(page.distanceCombo, "G64ViewDistanceLabel", "Render distance");
            for (int i = 0; i < farview::StepCount; i++)
                page.distanceItemIds[i] = AddItem(page.distanceCombo, farview::Steps[i].name, PackItem(i, farview::Steps[i].cost));
        }
    }
    for (size_t i = 0; i < kSwitchCount; i++) {
        snprintf(name, sizeof name, "G64Switch%zu", i);
        void* combo = NewCombo(dialog, name);
        if (!combo) continue;
        page.switchCombos[i] = combo;
        snprintf(name, sizeof name, "G64Switch%zuLabel", i);
        place(combo, name, kSwitchRows[i].label);
        page.switchItemIds[i][0] = AddItem(combo, kSwitchRows[i].off, PackItem(0, kNoCost));
        page.switchItemIds[i][1] = AddItem(combo, kSwitchRows[i].on, PackItem(1, kNoCost));
    }

    // Everything at or under the stock divider moves down by the rows added under the HDR row.
    page.extraTall = cells[cell - 1].comboY - hdrY;
    for (const char* below : { "Divider1", "Label2", "dxinstalledlabel", "Label1", "dxlabel", "D3D9ExLabel", "D3D9Ex", "Label11", "Button1", "Button2" }) {
        void* control = FindChild(dialog, below);
        if (!control) continue;
        int x = 0, controlY = 0;
        GetPos(control, x, controlY);
        page.moved.push_back({ control, controlY });
    }
    Layout(page);
    if (g_state.log)
        g_state.log("video options: Advanced dialog extended (%zu anti-aliasing methods, HDR output %s, generated frames %s, %zu switches)", page.aaChoices.size(),
                    page.hdrCombo ? "offered" : "not supported",
                    !page.generationCombo ? "left out (they need mod_materialsystem)" : CanChoose(page.generationOffer) ? "offered" : "shown as not usable", kSwitchCount);
    return true;
}

// True when `dialog` is the dialog extended (a new dialog at the address of a deleted one does not hold our list).
inline bool Extended(void* dialog)
{
    const Page& page = g_state.page;
    return page.dialog == dialog && page.aaCombo && FindChild(dialog, kAaComboName) == page.aaCombo;
}

// Shows what the renderer and the options file hold.
inline void ShowCurrent(Page& page)
{
    const std::vector<gtl::Option> options = gtl::ReadOptions(g_state.optionsFile);
    const g64gfx::RendererGraphics& graphics = g_state.graphics;
    int current = -1;
    const int running = graphics.hasAaMethods() ? graphics.getAaMethod() : -1;
    const bool aaOn = OptionOn(options, "gfx_aa");
    for (size_t i = 0; i < page.aaChoices.size() && current < 0; i++) {
        const AaChoice& choice = page.aaChoices[i];
        if (choice.method >= 0 ? choice.method == running : choice.on == aaOn) current = static_cast<int>(i);
    }
    if (current >= 0) ActivateItem(page.aaCombo, page.aaItemIds[current]);
    if (page.hdrCombo) ActivateItem(page.hdrCombo, page.hdrItemIds[graphics.hdrEnabled() ? 1 : 0]);
    if (page.generationCombo) ActivateItem(page.generationCombo, page.generationItemIds[GenerationState().chosen ? 1 : 0]);
    if (page.scaleCombo) {
        const int percent = atoi(gtl::ReadOptionValue(g_state.optionsFile, "gfx_render_scale").c_str());
        ActivateItem(page.scaleCombo, page.scaleItemIds[NearestRenderScale(percent)]);
    }
    if (page.distanceSlider || page.distanceCombo) {
        const std::string value = gtl::ReadOptionValue(g_state.optionsFile, "gfx_view_distance");
        const int stored = value.empty() ? (OptionOn(options, "gfx_unlimited_distance") ? farview::StepCount - 1 : 0) : atoi(value.c_str());
        const int step = std::clamp(stored, 0, farview::StepCount - 1);
        if (page.distanceSlider) SliderSetValue(page.distanceSlider, step, false);
        else ActivateItem(page.distanceCombo, page.distanceItemIds[step]);
    }
    for (size_t i = 0; i < kSwitchCount; i++)
        if (page.switchCombos[i]) ActivateItem(page.switchCombos[i], page.switchItemIds[i][OptionOn(options, kSwitchRows[i].key) ? 1 : 0]);
}

// Applies the page's choices and writes them to the options file.
inline void ApplyPage(Page& page)
{
    const g64gfx::RendererGraphics& graphics = g_state.graphics;
    std::vector<gtl::Option> options = gtl::ReadOptions(g_state.optionsFile);
    std::vector<gtl::Option> written;
    bool switches[kSwitchCount] = {};
    for (size_t i = 0; i < kSwitchCount; i++) {
        const int choice = page.switchCombos[i] ? ActiveChoice(page.switchCombos[i]) : -1;
        switches[i] = choice < 0 ? OptionOn(options, kSwitchRows[i].key) : choice == 1;
        written.push_back({ kSwitchRows[i].key, switches[i] });
    }
    const int aaIndex = ActiveChoice(page.aaCombo);
    bool aaOn = OptionOn(options, "gfx_aa");
    int aaMethod = -1;
    if (aaIndex >= 0 && aaIndex < static_cast<int>(page.aaChoices.size())) {
        const AaChoice& choice = page.aaChoices[aaIndex];
        aaOn = choice.on;
        aaMethod = choice.method;
        if (choice.method >= 0) gtl::WriteOptionValue(g_state.optionsFile, "gfx_aa_method", choice.name);
    }
    written.push_back({ "gfx_aa", aaOn });
    if (page.hdrCombo) {
        const bool hdr = ActiveChoice(page.hdrCombo) == 1;
        graphics.setHdr(hdr);
        written.push_back({ "gfx_hdr_output", hdr });
    }
    if (page.generationCombo && CanChoose(page.generationOffer)) {
        const bool generate = ActiveChoice(page.generationCombo) == 1;
        graphics.setFrameGeneration(generate);
        written.push_back({ "gfx_frame_generation", generate });
    }
    if (page.scaleCombo) {
        const int choice = ActiveChoice(page.scaleCombo);
        if (choice >= 0 && choice < kRenderScaleCount) {
            const int percent = kRenderScales[choice].percent;
            gtl::WriteOptionValue(g_state.optionsFile, "gfx_render_scale", std::to_string(percent));
            graphics.setRenderScale(percent);
        }
    }
    if (page.distanceSlider || page.distanceCombo) {
        const int step = page.distanceSlider ? SliderValue(page.distanceSlider) : ActiveChoice(page.distanceCombo);
        if (step >= 0 && step < farview::StepCount) {
            gtl::WriteOptionValue(g_state.optionsFile, "gfx_view_distance", std::to_string(step));
            g_state.setViewDistance(step);
        }
    }
    const auto on = [&](const char* key) {
        for (size_t i = 0; i < kSwitchCount; i++)
            if (!strcmp(kSwitchRows[i].key, key)) return switches[i];
        return false;
    };
    // Reversed depth is read when the device is made: the running value goes back, the new one waits in the file.
    if (graphics.setImageQuality)
        graphics.setImageQuality(aaOn, on("gfx_mip_bias"), on("gfx_shadow_res"), on("gfx_ssao"), on("gfx_soft_shadows"),
                                 on("gfx_hdr_tonemap"), g_state.reversedDepthRunning);
    // After the switches: a change of gfx_aa there picks SMAA or none, which the method chosen here replaces.
    if (aaMethod >= 0) graphics.setAaMethod(aaMethod);
    gtl::WriteOptions(g_state.optionsFile, written);
}

// ---- the hooks (game thread: vgui calls them)
inline void HookActivate(void* dialog)
{
    if (Extended(dialog)) Layout(g_state.page);
    else if (g_state.refusedDialog != dialog && !Extend(dialog)) g_state.refusedDialog = dialog;
    g_state.origActivate(dialog);
}

inline void HookResetData(void* dialog)
{
    g_state.origResetData(dialog);
    if (!Extended(dialog)) return;
    Layout(g_state.page);
    RefreshAaList(g_state.page);
    RefreshGenerationList(g_state.page);
    ShowCurrent(g_state.page);
}

inline void HookThink(void* dialog)
{
    g_state.origThink(dialog);
    Page& page = g_state.page;
    if (page.dialog != dialog) return;
    const uint64_t now = GetTickCount64();
    if (now - page.rendererCheckedAt < kRendererCheckMs) return;
    page.rendererCheckedAt = now;
    if (!Extended(dialog)) return;
    RefreshAaList(page);
    RefreshGenerationList(page);
}

inline void HookApplyChanges(void* dialog)
{
    const bool confirmed = static_cast<unsigned char*>(dialog)[FieldUseChanges] != 0;
    if (confirmed && Extended(dialog)) {
        RefreshAaList(g_state.page);   // a method refused since the last look is not written to the options file
        ApplyPage(g_state.page);
        // The hidden stock list writes mat_antialias: none, as the renderer's own method smooths the edges.
        ActivateItem(*reinterpret_cast<void**>(static_cast<unsigned char*>(dialog) + FieldAaCombo), 0);
    }
    g_state.origApplyChanges(dialog);
}

// Colours the anti-aliasing list's items by cost, after the scheme has given every menu item its colours.
inline void HookMenuItemScheme(void* item, void* scheme)
{
    g_state.origMenuItemScheme(item, scheme);
    void* data = *reinterpret_cast<void**>(static_cast<unsigned char*>(item) + FieldMenuItemUserData);
    if (!data) return;
    const int packed = At<KvGetIntFn>(RvaKvGetInt)(data, kItemKey, -1);
    const int cost = packed < 0 ? kNoCost : ItemCost(packed);
    if (cost < 0 || cost > 3) return;
    Virtual<void (*)(void*, uint32_t, uint32_t)>(item, VtSetDefaultColor)(item, kItemTextColour, kCostColour[cost]);
    Virtual<void (*)(void*, uint32_t, uint32_t)>(item, VtSetArmedColor)(item, kItemTextColour, kCostArmedColour[cost]);
}

// ---- installing
inline bool Swap(void** at, void* value)
{
    DWORD old;
    if (!VirtualProtect(at, sizeof *at, PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(at, value);
    VirtualProtect(at, sizeof *at, old, &old);
    return true;
}

// nullptr when GameUI.dll is the known build and none of the slots is changed.
inline const char* Check(unsigned char* ui)
{
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(ui);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(ui + dos->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage != kImageSize || nt->FileHeader.TimeDateStamp != kTimeStamp) return "GameUI.dll is not the known build";
    for (const Code& code : KnownCode)
        if (memcmp(ui + code.rva, code.bytes, sizeof code.bytes)) return "a GameUI.dll function differs from the known build";
    auto dialogVt = reinterpret_cast<unsigned char**>(ui + RvaDialogVt);
    if (dialogVt[SlotActivate] != ui + RvaActivate || dialogVt[SlotApplyChanges] != ui + RvaApplyChanges || dialogVt[SlotResetData] != ui + RvaResetData ||
        dialogVt[SlotThink] != ui + RvaThink)
        return "the Advanced video dialog's functions differ from the known build (or are already hooked)";
    if (reinterpret_cast<unsigned char**>(ui + RvaMenuItemVt)[SlotMenuItemScheme] != ui + RvaMenuItemScheme)
        return "the menu item's functions differ from the known build (or are already hooked)";
    return nullptr;
}

inline void Remove()
{
    for (State::Slot& slot : g_state.slots)
        if (slot.at && *slot.at == slot.hook) Swap(slot.at, slot.stock);
}

// Any thread, once GameUI.dll and the renderer are loaded. `renderer` is g64render.dll; `optionsFile` the product's options.
inline const char* Install(HMODULE gameUi, HMODULE renderer, const std::wstring& optionsFile, void (*log)(const char* format, ...),
                           void (*setViewDistance)(int step))
{
    auto ui = reinterpret_cast<unsigned char*>(gameUi);
    if (!ui || !renderer) return "GameUI.dll or g64render.dll is not loaded";
    if (const char* why = Check(ui)) return why;
    HMODULE vgui = GetModuleHandleW(L"vgui2.dll");
    auto create = vgui ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(vgui, "CreateInterface")) : nullptr;
    void* ipanel = create ? create("VGUI_Panel009", nullptr) : nullptr;
    if (!ipanel) return "vgui2.dll has no VGUI_Panel009";
    State& s = g_state;
    s.ui = ui;
    s.ipanel = ipanel;
    s.graphics = g64gfx::ResolveRendererGraphics(renderer);
    s.optionsFile = optionsFile;
    s.reversedDepthRunning = OptionOn(gtl::ReadOptions(optionsFile), "gfx_reversed_z");
    s.log = log;
    s.setViewDistance = setViewDistance;
    if (const char* why = CheckSlider(ui)) {
        if (log) log("video options: the render distance is a list (%s)", why);
    } else {
        MakeSliderVtable(s.sliderVt, ui);
    }
    s.origActivate = At<DialogFn>(RvaActivate);
    s.origApplyChanges = At<DialogFn>(RvaApplyChanges);
    s.origResetData = At<DialogFn>(RvaResetData);
    s.origThink = At<DialogFn>(RvaThink);
    s.origMenuItemScheme = At<SchemeFn>(RvaMenuItemScheme);
    auto dialogVt = reinterpret_cast<void**>(ui + RvaDialogVt);
    s.slots[0] = { dialogVt + SlotActivate, ui + RvaActivate, reinterpret_cast<void*>(&HookActivate) };
    s.slots[1] = { dialogVt + SlotApplyChanges, ui + RvaApplyChanges, reinterpret_cast<void*>(&HookApplyChanges) };
    s.slots[2] = { dialogVt + SlotResetData, ui + RvaResetData, reinterpret_cast<void*>(&HookResetData) };
    s.slots[3] = { reinterpret_cast<void**>(ui + RvaMenuItemVt) + SlotMenuItemScheme, ui + RvaMenuItemScheme, reinterpret_cast<void*>(&HookMenuItemScheme) };
    s.slots[4] = { dialogVt + SlotThink, ui + RvaThink, reinterpret_cast<void*>(&HookThink) };
    for (const State::Slot& slot : s.slots)
        if (!Swap(slot.at, slot.hook)) { Remove(); return "could not write a pointer"; }
    return nullptr;
}

}   // namespace gameui_video
