// Whole strings of text in vguimatsurface.dll: DrawPrintText (rva 13FB0; surface.DrawText and VGui labels) and
// GetTextSize (974B0; surface.GetTextSize). Needs the lookups of glyphlookup.h, which are per character.
//
// Drawing. The shipped loop collects quads until a character's glyph is on another texture page than the one before, then
// draws them: a material lookup, a render context, a dynamic mesh with its material bound, the vertices, a draw. Glyphs go
// to the pages in the order they were first shown, by all fonts of a size class, so one string changes pages back and forth.
// In the recordings of 30 Dec 2026 (rp_paralake_city) two thirds of surface.DrawText was this drawing, four fifths of it in
// the middle of a string. Here the whole string is looked up first, and a quad joins a later draw of its page if it touches
// no quad that is drawn in between.
//
// The same pixels:
// - The quads are the shipped ones, computed with the shipped roundings, and go through the shipped DrawQuadArray (147C0),
//   which clips them and writes the vertices. Only their grouping differs.
// - All quads of a string have the same top and bottom, so two of them overlap only if their horizontal spans do. A quad is
//   never moved past one it overlaps, so at every pixel the quads are blended in the shipped order.
// - Quads are moved later, never earlier. The last draw is therefore still the one with the last character, and the
//   material and mesh that stay bound after the call are the shipped ones.
// - A string is only drawn here if every character of it is in the caches. Looking them up has no side effects then, so it
//   does not matter that it all happens before the first draw. If one is missing (Windows has to draw it, and its page is
//   uploaded), or the font is a bitmap font, or no font of the amalgam has the character, the shipped function draws the
//   whole string.
//
// Measuring. The shipped loop asks for three fonts per character (its own and its neighbours', whose answer the width
// function ignores), then for the width through two calls. Here it is one font and one width, summed with the same float
// arithmetic. Nothing is remembered between calls, so there is nothing to go stale. A character that has no cached width is
// asked of the font itself, at the same point of the string.
#pragma once
#include "engine/patch.h"
#include "glyphlookup.h"

#include <emmintrin.h>

#include <algorithm>

namespace textdraw
{
using namespace enginepatch;

constexpr FunctionSite DrawPrintTextSite = { 0x13FB0, 0x44D, 0x3e810625e33e8a9eull }, GetTextSizeSite = { 0x974B0, 0x27F, 0x0bd640d4e5858e57ull };
constexpr size_t RvaDrawQuadArray = 0x147C0, RvaCharWidthsOfSurface = 0x17340, RvaTextureDictionary = 0x1E210, RvaIsUnderlined = 0x97A90, RvaIsSpace = 0xAEBB0;
constexpr size_t RvaGlyphCache = 0x1330C0, RvaMaterialSystem = 0x1479F8;
// The code between the two functions and the font caches that the rewrites stand in for, and the functions they call.
inline constexpr FunctionSite Mirrored[] = {
    { 0x97730, 0xC7, 0x480885e9cbce179bull },                    // widths of a character through the font manager
    { 0x99270, 0x54, 0xd43fe2be348b5a71ull },                    // width of a character between two others
    { 0x99E90, 0x38, 0x2a13394eff4e8c06ull },                    // font of an amalgam for a character
    { 0x99ED0, 0x18, 0x0728732af2061313ull },                    // height of an amalgam
    { 0x99F10, 0x04, 0x1c797ef6febd9160ull },                    // width of a character that no font has
    { 0x99F50, 0x15, 0xa4e23a680d3a5bceull },                    // whether an amalgam is underlined
    { RvaCharWidthsOfSurface, 0x3B, 0xa6e4141632cdede5ull },
    { RvaIsUnderlined, 0x37, 0xb327337567027787ull },
    { RvaDrawQuadArray, 0x701, 0x8274bce10e4d1d89ull },
    { RvaTextureDictionary, 0x08, 0xeaad83aec917005aull },
    { RvaIsSpace, 0x0A, 0xefd973d972bb2333ull },
};

// CMatSystemSurface.
constexpr size_t SurfaceOriginX = 0x10, SurfaceOriginY = 0x14, SurfaceTextColor = 0x30, SurfaceTextX = 0x34, SurfaceTextY = 0x38;
constexpr size_t SurfaceMesh = 0x40, SurfaceWhite = 0x310, SurfaceTextFont = 0x3C0;
constexpr size_t SlotGetFontTall = 0x230, SlotGetCharWidths = 0x250;
// The font manager's amalgams: an array of 72-byte entries and its size. An amalgam: its ranges of characters (first, last,
// font), their number, and the width of a character that no font has.
constexpr size_t ManagerAmalgams = 0x00, ManagerCount = 0x10, AmalgamSize = 72;
constexpr size_t AmalgamRanges = 0x00, AmalgamRangeCount = 0x10, AmalgamMissingWidth = 0x40;
struct FontRange { int first, last; char* font; };
constexpr size_t FontSlotGetCharWidths = 0x20;
// Of the texture dictionary, the material system and its render context.
constexpr size_t SlotGetTextureMaterial = 0x38, SlotGetRenderContext = 0x310, SlotAddRef = 0x00, SlotRelease = 0x08, SlotGetDynamicMesh = 0x1B0;

// A character's rectangle as DrawQuadArray takes it: the top left corner with its texture coordinates, then the bottom right.
struct Quad { float left, top, u0, v0, right, bottom, u1, v1; };
static_assert(sizeof(Quad) == 32);

using DrawPrintTextFn = void(char* surface, const wchar_t* text, int length, int type);
using GetTextSizeFn = void(char* manager, int font, const wchar_t* text, int* wide, int* tall);
using DrawQuadArrayFn = void(char* surface, int count, const Quad* quads, const unsigned char* color, bool clip);

inline unsigned char* g_module;
inline DrawPrintTextFn* g_drawPrintText;   // trampolines: the shipped functions
inline GetTextSizeFn* g_getTextSize;
inline bool g_space[128];                  // the module's iswspace for ASCII

struct Report { uint64_t strings, shipped, draws, shippedDraws; };   // game thread; draws of the strings drawn here, before and after
inline Report g_report;

template <class Function>
Function* Shipped(size_t rva) { return reinterpret_cast<Function*>(g_module + rva); }

inline bool IsSpace(wchar_t ch)
{
    return ch < std::size(g_space) ? g_space[ch] : Shipped<int(wchar_t)>(RvaIsSpace)(ch) != 0;
}

// nullptr where the shipped functions print that there is no such font.
inline const char* AmalgamOf(const char* manager, int font)
{
    if (font <= 0 || At<int>(manager, ManagerCount) < font) return nullptr;
    return At<const char*>(manager, ManagerAmalgams) + static_cast<size_t>(font) * AmalgamSize;
}

inline char* FontFor(const char* amalgam, wchar_t ch)
{
    const FontRange* ranges = At<const FontRange*>(amalgam, AmalgamRanges);
    const int count = At<int>(amalgam, AmalgamRangeCount);
    for (int i = 0; i < count; i++)
        if (ch >= ranges[i].first && ch <= ranges[i].last) return ranges[i].font;
    return nullptr;
}

inline bool HasCachedWidths(const char* font)
{
    return Method<void>(font, FontSlotGetCharWidths) == Shipped<void>(glyphlookup::RvaAbc);
}

// One draw of quads on one page, as 14168-141E6 does it.
inline void DrawPage(char* surface, int textureId, const Quad* quads, int count)
{
    void* const dictionary = Shipped<void*()>(RvaTextureDictionary)();
    void* material = Method<void*(void*, int)>(dictionary, SlotGetTextureMaterial)(dictionary, textureId);
    if (!material) material = At<void*>(surface, SurfaceWhite);
    void* const system = At<void*>(g_module, RvaMaterialSystem);
    void* const context = Method<void*(void*)>(system, SlotGetRenderContext)(system);
    Method<void(void*)>(context, SlotAddRef)(context);
    At<void*>(surface, SurfaceMesh) = Method<void*(void*, bool, void*, void*, void*)>(context, SlotGetDynamicMesh)(context, true, nullptr, nullptr, material);
    Method<void(void*)>(context, SlotRelease)(context);
    Shipped<DrawQuadArrayFn>(RvaDrawQuadArray)(surface, count, quads, reinterpret_cast<const unsigned char*>(surface + SurfaceTextColor), true);
}

// The quads of one string, in the order of its characters. Longer strings go to the shipped function.
constexpr int MaxQuads = 256;
struct Line
{
    Quad quads[MaxQuads];
    int pages[MaxQuads];     // the texture id of each quad
    int count = 0;
};

// The draws of a line, last one first.
struct Draws
{
    struct Draw { int page, quads; float left; };   // left: of its leftmost quad
    Draw list[MaxQuads];
    int of[MaxQuads];                               // the draw of each quad
    int count = 0;
};

// Goes through the quads from the last to the first. Every draw found so far follows the quad at hand in the shipped order;
// the quad joins the next one of its page unless a draw before that has a quad it overlaps.
inline void GroupByPage(const Line& line, Draws& draws)
{
    for (int i = line.count - 1; i >= 0; i--)
    {
        int d = draws.count - 1;
        while (d >= 0 && draws.list[d].page != line.pages[i]) d = line.quads[i].right <= draws.list[d].left ? d - 1 : -1;
        if (d < 0) draws.list[d = draws.count++] = { line.pages[i], 0, line.quads[i].left };
        draws.of[i] = d;
        draws.list[d].quads++;
        draws.list[d].left = (std::min)(draws.list[d].left, line.quads[i].left);
    }
}

inline void DrawLine(char* surface, const Line& line)
{
    int changes = 0;
    for (int i = 1; i < line.count; i++) changes += line.pages[i] != line.pages[i - 1];
    g_report.shippedDraws += static_cast<uint64_t>(changes) + 1;
    if (!changes)
    {
        g_report.draws++;
        return DrawPage(surface, line.pages[0], line.quads, line.count);
    }

    Draws draws;
    GroupByPage(line, draws);
    g_report.draws += static_cast<uint64_t>(draws.count);

    Quad sorted[MaxQuads];
    int next[MaxQuads];
    for (int d = draws.count - 1, at = 0; d >= 0; at += draws.list[d--].quads) next[d] = at;
    for (int i = 0; i < line.count; i++) sorted[next[draws.of[i]]++] = line.quads[i];
    const Quad* quads = sorted;
    for (int d = draws.count - 1; d >= 0; quads += draws.list[d--].quads) DrawPage(surface, draws.list[d].page, quads, draws.list[d].quads);
}

// The quads of a string and how far it moves the text position; false when a character is not in the caches.
inline bool LayOut(char* surface, int font, const wchar_t* text, int length, int type, Line& line, int& advance)
{
    using namespace glyphlookup;
    const char* amalgam = AmalgamOf(static_cast<const char*>(g_fontManager), font);
    if (!amalgam || Method<void>(surface, SlotGetCharWidths) != Shipped<void>(RvaCharWidthsOfSurface) || g_isBitmapFont(g_fontManager, font)) return false;

    char* const cache = reinterpret_cast<char*>(g_module + RvaGlyphCache);
    const size_t textureIndex = TextureIndex(font, type);
    const bool underlined = Shipped<bool(void*, int)>(RvaIsUnderlined)(g_fontManager, font);
    const float top = static_cast<float>(At<int>(surface, SurfaceTextY) + At<int>(surface, SurfaceOriginY));
    const float bottom = static_cast<float>(Method<int(void*, int)>(surface, SlotGetFontTall)(surface, font)) + top;
    int origin = At<int>(surface, SurfaceOriginX) + At<int>(surface, SurfaceTextX);
    int x = 0;
    for (int i = 0; i < length; i++)
    {
        const wchar_t ch = text[i];
        const char* const face = FontFor(amalgam, ch);
        Widths widths;
        if (!face || !HasCachedWidths(face) || !CachedWidths(face, ch, widths)) return false;
        // An underlined character is drawn over its whole width, the line under it included.
        if (underlined) origin -= widths.a;
        const int whole = widths.a + widths.b + widths.c;
        if (underlined || !IsSpace(ch))
        {
            int page;
            const float* uv = CachedGlyph(cache, font, ch, textureIndex, page);
            if (!uv) return false;
            // The sums are the shipped ones (1420E-14289): in double, rounded to float once, then the width added in float.
            const float left = static_cast<float>(static_cast<double>(widths.a) + static_cast<double>(origin + x));
            const float right = static_cast<float>(underlined ? whole : widths.b) + left;
            if (right < left) return false;     // GroupByPage takes the left edge for the leftmost
            line.quads[line.count] = { left, top, uv[0], uv[1], right, bottom, uv[2], uv[3] };
            line.pages[line.count++] = page;
        }
        x += whole;
    }
    advance = x;
    return true;
}

inline void FastDrawPrintText(char* surface, const wchar_t* text, int length, int type)
{
    const int font = At<int>(surface, SurfaceTextFont);
    if (!text || !font) return;
    Line line;
    int advance;
    if (length <= 0 || length > MaxQuads || !LayOut(surface, font, text, length, type, line, advance))
    {
        g_report.shipped++;
        return g_drawPrintText(surface, text, length, type);
    }
    g_report.strings++;
    if (line.count) DrawLine(surface, line);
    At<int>(surface, SurfaceTextX) += advance;
}

inline void FastGetTextSize(char* manager, int font, const wchar_t* text, int* wide, int* tall)
{
    const char* const amalgam = text ? AmalgamOf(manager, font) : nullptr;
    if (!amalgam) return g_getTextSize(manager, font, text, wide, tall);

    *wide = 0;
    const int lineTall = Shipped<int(const char*)>(0x99ED0)(amalgam);
    *tall = lineTall;
    float x = 0;
    for (; *text; text++)
    {
        if (*text == L'\n')
        {
            *tall += lineTall;
            x = 0;
            continue;
        }
        char* const face = FontFor(amalgam, *text);
        glyphlookup::Widths widths = { 0, 0, 0 };
        if (!face) widths.b = At<int>(amalgam, AmalgamMissingWidth);
        else if (!HasCachedWidths(face) || !glyphlookup::CachedWidths(face, *text, widths))
            Method<void(char*, int, int*, int*, int*)>(face, FontSlotGetCharWidths)(face, *text, &widths.a, &widths.b, &widths.c);
        x += static_cast<float>(widths.a + widths.b + widths.c);
        // x is a sum of whole numbers, so the shipped rounding up (976A8-976E4) leaves it as it is.
        if (x > static_cast<float>(*wide)) *wide = _mm_cvttss_si32(_mm_set_ss(x));
    }
}

// ---- Installing ---------------------------------------------------------------------------------------------------------

struct Entry
{
    size_t rva;
    unsigned char bytes[5];    // the first instruction, which runs in the trampoline
    void* rewrite;
};
inline const Entry Entries[] = {
    { DrawPrintTextSite.rva, { 0x44, 0x89, 0x4C, 0x24, 0x20 }, reinterpret_cast<void*>(&FastDrawPrintText) },   // mov [rsp+20h], r9d
    { GetTextSizeSite.rva, { 0x4C, 0x89, 0x4C, 0x24, 0x20 }, reinterpret_cast<void*>(&FastGetTextSize) },       // mov [rsp+20h], r9
};
constexpr size_t TrampolineSize = 24, StubSize = 16, EntryStubs = TrampolineSize + StubSize;
constexpr size_t StubBytes = std::size(Entries) * EntryStubs;
inline unsigned char* g_stubs;

// nullptr when the module is the known build, else why not.
inline const char* CheckSite(const unsigned char* module)
{
    for (const FunctionSite& site : { DrawPrintTextSite, GetTextSizeSite })
        if (!MatchesBuild(module, site)) return "the text functions differ from the known build (or are already rewritten)";
    for (const FunctionSite& site : Mirrored)
        if (!MatchesBuild(module, site)) return "the font manager or the drawing of quads differs from the known build";
    return nullptr;
}

// An entry that no longer holds our jump is left as it is; the others are still restored.
inline const char* Unhook()
{
    const char* why = nullptr;
    for (size_t i = 0; i < std::size(Entries); i++)
    {
        unsigned char* const at = g_module + Entries[i].rva;
        const Rel32Instruction jump = Rel32(0xE9, at, g_stubs + i * EntryStubs + TrampolineSize);
        const char* failed = RestoreWhy(RestoreCode(at, jump.bytes, Entries[i].bytes, sizeof jump.bytes), "a text function was rewritten by another module since");
        if (!why) why = failed;
    }
    return why;
}

// glyphlookup.h has to be installed: its functions and tables are used here. `stubs`: StubBytes of executable memory within
// 2 GB of the module.
inline bool HookSite(unsigned char* module, unsigned char* stubs)
{
    g_module = module;
    g_stubs = stubs;
    for (size_t ch = 0; ch < std::size(g_space); ch++) g_space[ch] = Shipped<int(wchar_t)>(RvaIsSpace)(static_cast<wchar_t>(ch)) != 0;
    for (size_t i = 0; i < std::size(Entries); i++)
    {
        const Entry& entry = Entries[i];
        unsigned char* const trampoline = stubs + i * EntryStubs;
        memcpy(trampoline, entry.bytes, sizeof entry.bytes);
        WriteAbsoluteJump(trampoline + sizeof entry.bytes, module + entry.rva + sizeof entry.bytes);
        WriteAbsoluteJump(trampoline + TrampolineSize, entry.rewrite);
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, StubBytes);
    g_drawPrintText = reinterpret_cast<DrawPrintTextFn*>(stubs);
    g_getTextSize = reinterpret_cast<GetTextSizeFn*>(stubs + EntryStubs);
    for (size_t i = 0; i < std::size(Entries); i++)
        if (!WriteCode(module + Entries[i].rva, Rel32(0xE9, module + Entries[i].rva, stubs + i * EntryStubs + TrampolineSize).bytes, sizeof Rel32Instruction::bytes))
        {
            if (i) WriteCode(module + Entries[0].rva, Entries[0].bytes, sizeof Entries[0].bytes);   // nothing stays rewritten
            return false;
        }
    return true;
}
}
