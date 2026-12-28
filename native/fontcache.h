// The pixels of characters Windows has drawn are kept, so that surface.CreateFont does not have the whole screen's text drawn again
// (vgui_font_cache).
//
// The client follows every surface.CreateFont with a call that empties vguimatsurface.dll's whole glyph cache (17210, DA70), also
// when the font is new or defined as before. The next frame has every character on the screen drawn by Windows again, through 98E60,
// in freezes of 70 to 88 ms. The fonts themselves live on: the font manager gives an equal definition the same font object (97320).
// So 98E60 is answered with the pixels it gave for the same font object, character and size before.
//
// The cache is still emptied, and its pages, texture numbers, coordinates and uploads are the game's own. Keeping the glyphs in the
// cache instead would save the uploads too, but it can be told apart: the numbers surface.GetTextureID returns come from the same
// list as the pages', and a font that the scheme loader redefines keeps its old characters only if they were drawn since the last
// emptying.
//
// The pixels belong to a font's device context, which keeps the same font for as long as it exists. They are dropped
// - when the context is deleted: Windows uses the handle's number again;
// - when the game added a font file. Windows then picks the face behind an existing font handle again: a handle made for "Roboto" at
//   weight 700 draws the thickened regular face until Roboto-Bold.ttf is added, and the real bold face from then on. Two functions
//   add font files, both reached through a virtual table only: vguimatsurface.dll 10F90 and vgui2.dll 12310.
//
// Not done: fetching a new font's ASCII widths with one call of GetCharABCWidthsW instead of one call each (2.8 against 0.1 ms per
// font). The widths are the same, but Windows then draws some characters with other edge pixels (Verdana, 57 high, '8').
#pragma once
#include "engine/patch.h"

#include <atomic>
#include <cstddef>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fontcache
{
using namespace enginepatch;

// The pixels of drawn characters, RGBA. Two generations bound the memory: when the young one is full it becomes the old one and the
// old one goes; what is asked for moves to the young one.
class PixelStore
{
public:
    static constexpr size_t MaxGenerationBytes = 16 * 1024 * 1024;

    // nullptr: not kept.
    const std::vector<std::byte>* Find(HDC context, uint64_t character)
    {
        if (const auto* pixels = young_.Find(context, character)) return pixels;
        std::vector<std::byte>* const old = old_.Find(context, character);
        return old ? &Keep(context, character, std::move(*old)) : nullptr;
    }

    const std::vector<std::byte>& Keep(HDC context, uint64_t character, std::vector<std::byte> pixels)
    {
        if (young_.bytes + pixels.size() > MaxGenerationBytes) old_ = std::exchange(young_, {});
        young_.bytes += pixels.size();
        return young_.fonts[context][character] = std::move(pixels);
    }

    void DropFont(HDC context)
    {
        young_.fonts.erase(context);
        old_.fonts.erase(context);
    }

    void DropAll()
    {
        young_ = {};
        old_ = {};
    }

    size_t Bytes() const { return young_.bytes + old_.bytes; }

private:
    struct Generation
    {
        std::unordered_map<HDC, std::unordered_map<uint64_t, std::vector<std::byte>>> fonts;
        size_t bytes = 0;   // put in since it began; what was dropped since still counts

        std::vector<std::byte>* Find(HDC context, uint64_t character)
        {
            const auto font = fonts.find(context);
            if (font == fonts.end()) return nullptr;
            const auto found = font->second.find(character);
            return found == font->second.end() || found->second.empty() ? nullptr : &found->second;
        }
    };
    Generation young_, old_;
};

// ---- The game's functions and ours in their place. Game thread only, the reports excepted. ----------------------------

// Made by Hook, deleted by Unhook; without it our functions only pass the call on. Not a static object: the module
// deletes its fonts when the process ends, after our destructors.
inline PixelStore* g_kept;

using DrawFn = void (*)(const char* font, wchar_t character, int wide, int tall, std::byte* rgba);
using DeleteDcFn = decltype(&DeleteDC);
using AddFontFileFn = bool (*)(void* owner, const char* fontName, const char* file);
inline DrawFn g_draw;
inline DeleteDcFn g_deleteDc;
inline AddFontFileFn g_surfaceAddFile, g_localizeAddFile;

struct Report
{
    std::atomic<uint64_t> drawn, repeated;   // characters drawn by Windows, and answered with kept pixels
    std::atomic<size_t> bytes;
};
inline Report g_report;

constexpr size_t FontContext = 0x10;   // the font object's device context

// 98E60. The caller (DF00, the only one) hands in a cleared picture.
inline void DrawCharacter(const char* font, wchar_t character, int wide, int tall, std::byte* rgba)
{
    constexpr int LargestSide = 256;   // of a glyph cache page
    HDC context;
    memcpy(&context, font + FontContext, sizeof context);
    if (!g_kept || !context || wide <= 0 || tall <= 0 || wide > LargestSide || tall > LargestSide) return g_draw(font, character, wide, tall, rgba);

    const uint64_t key = static_cast<uint64_t>(wide) << 32 | static_cast<uint64_t>(tall) << 16 | character;
    if (const std::vector<std::byte>* pixels = g_kept->Find(context, key))
    {
        memcpy(rgba, pixels->data(), pixels->size());
        g_report.repeated.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_draw(font, character, wide, tall, rgba);
    g_report.drawn.fetch_add(1, std::memory_order_relaxed);
    std::vector<std::byte> pixels(rgba, rgba + static_cast<size_t>(wide) * static_cast<size_t>(tall) * 4);
    // An empty picture is a space, or Windows was out of memory for the moment: that one is asked for again.
    if (pixels[0] == std::byte{} && !memcmp(pixels.data(), pixels.data() + 1, pixels.size() - 1)) return;
    g_kept->Keep(context, key, std::move(pixels));
    g_report.bytes.store(g_kept->Bytes(), std::memory_order_relaxed);
}

inline BOOL WINAPI DeleteFontContext(HDC context)
{
    if (g_kept) g_kept->DropFont(context);
    return g_deleteDc(context);
}

inline bool AddFontFile(AddFontFileFn add, void* owner, const char* fontName, const char* file)
{
    const bool added = add(owner, fontName, file);
    if (g_kept) g_kept->DropAll();
    return added;
}
inline bool SurfaceAddFontFile(void* surface, const char* fontName, const char* file) { return AddFontFile(g_surfaceAddFile, surface, fontName, file); }
inline bool LocalizeAddFontFile(void* localize, const char* fontName, const char* file) { return AddFontFile(g_localizeAddFile, localize, fontName, file); }

// ---- The patch: pointers only -------------------------------------------------------------------------------------------

constexpr FunctionSite DrawSite = { 0x98E60, 0x3D1, 0xA62EB428BD35052B };
constexpr FunctionSite SurfaceAddFileSite = { 0x10F90, 0x18D, 0xEBF7495A86FEEDCF };
constexpr FunctionSite ReliedOn[] = {
    DrawSite,
    SurfaceAddFileSite,
    { 0xDF00, 0xAB4, 0x697F015BEDEB928A },    // the one caller of 98E60
    { 0x97320, 0x174, 0x8191147655C9507B },   // finds or makes a font object
    { 0x987E0, 0x307, 0x9336C9F4026CBD3B },   // makes its context and selects its font
    { 0x98790, 0x4E, 0x2F3F2F035A01757F },    // deletes them, with the module's one call of DeleteDC
};
constexpr FunctionSite LocalizeAddFileSite = { 0x12310, 0x79, 0xDFE218D1E00D0253 };

constexpr size_t RvaDrawSlot = 0xF9FB8, RvaSurfaceAddFileSlot = 0xD76E0, RvaLocalizeAddFileSlot = 0x661F8;   // in virtual tables
constexpr size_t RvaDeleteDcImport = 0xD6080;

struct PointerPatch
{
    unsigned char* slot;
    const void* original;
    const void* replacement;

    Restore Apply() const { return RestoreCode(slot, &original, &replacement, sizeof original); }
    Restore Undo() const { return RestoreCode(slot, &replacement, &original, sizeof original); }
};
constexpr size_t PatchCount = 4;
inline PointerPatch g_patches[PatchCount];

// nullptr: the known builds, not patched yet.
inline const char* CheckSite(const unsigned char* surface, const unsigned char* vgui)
{
    for (const FunctionSite& site : ReliedOn)
        if (!MatchesBuild(surface, site)) return "the font code differs from the known build";
    if (!MatchesBuild(vgui, LocalizeAddFileSite)) return "vgui2.dll differs from the known build";
    const auto holds = [](const unsigned char* slot, const unsigned char* function) { return !memcmp(slot, &function, sizeof function); };
    if (!holds(surface + RvaDrawSlot, surface + DrawSite.rva) || !holds(surface + RvaSurfaceAddFileSlot, surface + SurfaceAddFileSite.rva)
        || !holds(vgui + RvaLocalizeAddFileSlot, vgui + LocalizeAddFileSite.rva))
        return "the font functions are already redirected";
    return nullptr;
}

template <class Function>
PointerPatch Redirect(unsigned char* slot, Function& original, Function replacement)
{
    memcpy(&original, slot, sizeof original);
    return { slot, reinterpret_cast<const void*>(original), reinterpret_cast<const void*>(replacement) };
}

// Game thread. Every pointer is tried; the first failure is returned.
inline const char* Unhook()   // nullptr when restored
{
    const char* why = nullptr;
    for (const PointerPatch& patch : g_patches)
        if (const char* patchWhy = RestoreWhy(patch.Undo(), "a font function was redirected by another module since"); !why) why = patchWhy;
    delete std::exchange(g_kept, nullptr);
    return why;
}

// Game thread, after CheckSite.
inline const char* Hook(unsigned char* surface, unsigned char* vgui)   // nullptr when patched
{
    g_kept = new PixelStore;
    // What drops goes in before what keeps.
    g_patches[0] = Redirect(surface + RvaDeleteDcImport, g_deleteDc, &DeleteFontContext);
    g_patches[1] = Redirect(surface + RvaSurfaceAddFileSlot, g_surfaceAddFile, &SurfaceAddFontFile);
    g_patches[2] = Redirect(vgui + RvaLocalizeAddFileSlot, g_localizeAddFile, &LocalizeAddFontFile);
    g_patches[3] = Redirect(surface + RvaDrawSlot, g_draw, &DrawCharacter);
    for (size_t i = 0; i < PatchCount; i++)
    {
        if (g_patches[i].Apply() == Restore::Done) continue;
        while (i-- > 0) g_patches[i].Undo();
        delete std::exchange(g_kept, nullptr);
        return "a page could not be unprotected";
    }
    return nullptr;
}
}
