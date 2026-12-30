// Per-character glyph lookups of the text path in vguimatsurface.dll.
//
// Every character that a VGui label or a surface.DrawText call draws is looked up twice in a
// CUtlRBTree. CWin32Font::GetCharABCWidths (rva 98B20, a virtual of the font) finds its spacing
// in the font's width cache (font+40h, 14-byte nodes). CFontTextureCache::GetTextureForChar
// (rva DEC0; DrawPrintText and DrawGetUnicodeCharRenderInfo call it per character) hands one
// character to GetTextureForChars (DF00), which allocates two stack arrays, asks the font
// manager whether the font is a bitmap font and which font of the amalgam draws the character,
// and finds the glyph's texture page and coordinates in the glyph cache (cache+C00h, 36-byte
// nodes). Each tree level calls the tree's less function through a pointer, up to twice, and
// fetches the node's links through a non-inlined accessor (99770, F340) that also checks a
// thread-safe static. In the recorded DarkRP traces (captures 20261208-012708 and -015150,
// stock modules) these were the largest native share of text drawing: sampled game-thread time
// per frame of 0.021-0.025 ms in 98B20, 0.016-0.022 in 99770, 0.013-0.017 in F340, about 0.015
// in DF00 and 0.015 in the block holding the glyph cache's less function (DA40).
//
// Both entries jump here. A character whose width is cached, and a glyph that is cached and
// rendered, are answered from the same tree node the stock code would read, with the same
// outputs: the same font manager calls in the same order, the same validity check of the
// found node, the same values written in the same order. Everything else (a character not
// cached yet, which goes to GDI; a glyph not cached or not rendered, which goes to the material
// system; a bitmap font; a character no font of the amalgam draws) runs the stock code as
// before: GetCharABCWidths through a trampoline, GetTextureForChar's one call of
// GetTextureForChars.
//
// The walk takes the same path as the stock search: from the root, left while the key is
// less than the node, right while the node is less than the key. When a tree's less function
// is the stock one (98AF0: the 16-bit character; DA40: font handle, then character) the walk
// compares inline; any other less function is called as before. The entry bytes and the code
// the fast paths mirror are verified first; removal writes the entry bytes back.
//
// Most searches walk nothing: the place where a key was found last is tried first. A tree holds
// a key once, so a node in use with that key is the one the walk would end at.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

#include "engine/patch.h"

namespace glyphlookup
{
constexpr size_t RvaAbc = 0x98B20, RvaAbcEnd = 0x98E5A, RvaAbcLess = 0x98AF0;
constexpr size_t RvaGlyphEntry = 0xDEC0, RvaGlyphs = 0xDF00, RvaGlyphsEnd = 0xE9B4, RvaGlyphLess = 0xDA40;
constexpr size_t RvaFontManagerFn = 0x974A0, RvaFontForChar = 0x97990, RvaIsBitmapFont = 0x97DC0, RvaIsAdditiveFont = 0x97E00;

// GetCharABCWidths starts with mov [rsp+18h], rbx: five position-independent bytes that move to the trampoline.
inline const unsigned char AbcEntry[5] = { 0x48, 0x89, 0x5C, 0x24, 0x18 };
// GetTextureForChar: GetTextureForChars(this, font, type, &ch, id, coords, 1).
inline const unsigned char GlyphEntry[] = {
    0x66, 0x44, 0x89, 0x4C, 0x24, 0x20, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x44, 0x24, 0x78, 0x4C, 0x8D, 0x4C, 0x24, 0x68,
    0xC7, 0x44, 0x24, 0x30, 0x01, 0x00, 0x00, 0x00, 0x48, 0x89, 0x44, 0x24, 0x28, 0x48, 0x8B, 0x44, 0x24, 0x70, 0x48, 0x89,
    0x44, 0x24, 0x20, 0xE8, 0x10, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x48, 0xC3 };
// FontManager(): lea rax, [rip+88089h] (the font manager at 11F530); ret.
inline const unsigned char FontManagerFn[] = { 0x48, 0x8D, 0x05, 0x89, 0x80, 0x08, 0x00, 0xC3 };
// FNV-1a of the code the fast paths mirror and of the font manager queries they call.
struct HashedRange { size_t begin, end; uint64_t hash; };
inline const HashedRange Mirrored[] = {
    { RvaAbc, RvaAbcEnd, 0x33f2bf410ce55b25ull },
    { RvaGlyphs, RvaGlyphsEnd, 0x697f015bedeb928aull },
    { RvaFontForChar, 0x979CE, 0x901b51519dd59e86ull },
    { RvaIsBitmapFont, 0x97DFF, 0x58481e86f6c8ddf8ull },
    { RvaIsAdditiveFont, 0x97E40, 0xa742014231722fd4ull },
};

// CUtlRBTree<T, unsigned short> as the module reads it: the less function, the node array, the number of nodes
// allocated, the root, the last node allocated. A node is four 16-bit links (left, right, parent, colour), then T.
constexpr size_t TreeLess = 0x00, TreeNodes = 0x08, TreeAllocated = 0x10, TreeRoot = 0x18, TreeLastAlloc = 0x1E, NodeElement = 8;
constexpr uint16_t InvalidIndex = 0xFFFF;
// The width cache in CWin32Font and its element: the character, then b (16 bits), a and c (8 bits each).
constexpr size_t FontWidths = 0x40, AbcNodeSize = 14;
constexpr size_t AbcChar = 0, AbcB = 2, AbcA = 4, AbcC = 5;
// The glyph cache in CFontTextureCache, its element (font, character, page, texture coordinates), and the page table:
// per page eight 16-bit texture ids, one per draw type.
constexpr size_t CacheGlyphs = 0xC00, CachePages = 0xC28, GlyphNodeSize = 36;
constexpr size_t GlyphFont = 0, GlyphChar = 4, GlyphPage = 8, GlyphCoords = 12;
constexpr int PageTextureIds = 8;

using LessFn = bool (*)(const void* a, const void* b);
using AbcFn = void (*)(char* font, int ch, int* a, int* b, int* c);
using GlyphsFn = bool (*)(char* cache, int font, int type, const wchar_t* chars, int* textureIds, float** coords, int count);
using FontManagerQuery = bool (*)(void* manager, int font);
using FontForCharFn = void* (*)(void* manager, int font, wchar_t ch);

inline LessFn g_abcLess, g_glyphLess;   // the stock less functions
inline AbcFn g_abc;                     // trampoline: the stock GetCharABCWidths
inline GlyphsFn g_glyphs;
inline void* g_fontManager;
inline FontManagerQuery g_isBitmapFont, g_isAdditiveFont;
inline FontForCharFn g_fontForChar;

// The element of a found node, or nullptr where the stock IsValidIndex check (98BCF, E42F) rejects the index.
inline char* ValidElement(const char* tree, uint16_t index, size_t nodeSize)
{
    if (index == InvalidIndex || index >= *reinterpret_cast<const uint32_t*>(tree + TreeAllocated)) return nullptr;
    if (index > *reinterpret_cast<const uint16_t*>(tree + TreeLastAlloc)) return nullptr;
    char* node = *reinterpret_cast<char* const*>(tree + TreeNodes) + size_t(index) * nodeSize;
    if (*reinterpret_cast<const uint16_t*>(node) == index) return nullptr;   // a free node links to itself
    return node + NodeElement;
}

// Where each key was found last, by a hash of the key (game thread only, as the trees). A wrong guess costs one comparison.
constexpr size_t Guesses = 4096;
inline uint16_t g_abcGuesses[Guesses], g_glyphGuesses[Guesses];

inline size_t GuessSlot(uint64_t key) { return static_cast<size_t>(key * 0x9E3779B97F4A7C15ull >> 52); }
static_assert(Guesses == size_t(1) << (64 - 52));

// The node the stock search finds, or InvalidIndex. `keyOf` gives the inline comparison key of an element when the
// tree's less function is the stock one.
template <size_t NodeSize, class Key, class KeyOf>
uint16_t Find(const char* tree, const void* key, LessFn stockLess, uint16_t& guess, KeyOf keyOf)
{
    const LessFn less = *reinterpret_cast<const LessFn*>(tree + TreeLess);
    const char* nodes = *reinterpret_cast<const char* const*>(tree + TreeNodes);
    uint16_t index = *reinterpret_cast<const uint16_t*>(tree + TreeRoot);
    if (less == stockLess)
    {
        // The keys are integers, so "neither less" is equality, and the side to go down is picked by address
        // (no branch on the comparison, which a search mispredicts at about every other level).
        const Key wanted = keyOf(static_cast<const char*>(key));
        // An emptied tree has no root and says nothing about which of its nodes were ever written.
        if (index == InvalidIndex) return InvalidIndex;
        if (const char* guessed = ValidElement(tree, guess, NodeSize); guessed && keyOf(guessed) == wanted) return guess;
        while (index != InvalidIndex)
        {
            const char* node = nodes + size_t(index) * NodeSize;
            const Key here = keyOf(node + NodeElement);
            if (here == wanted) break;
            index = *reinterpret_cast<const uint16_t*>(node + (here < wanted ? 2 : 0));
        }
        if (index != InvalidIndex) guess = index;
        return index;
    }
    while (index != InvalidIndex)
    {
        const char* node = nodes + size_t(index) * NodeSize;
        if (less(key, node + NodeElement)) index = *reinterpret_cast<const uint16_t*>(node);
        else if (less(node + NodeElement, key)) index = *reinterpret_cast<const uint16_t*>(node + 2);
        else break;
    }
    return index;
}

// The width cache compares the character as an unsigned 16-bit value (98AF0).
inline uint16_t FindAbc(const void* key, const char* tree)
{
    uint16_t& guess = g_abcGuesses[GuessSlot(reinterpret_cast<uintptr_t>(tree) ^ uint64_t(*static_cast<const uint16_t*>(key)) << 48)];
    return Find<AbcNodeSize, uint16_t>(tree, key, g_abcLess, guess,
                                       [](const char* element) { return *reinterpret_cast<const uint16_t*>(element + AbcChar); });
}

// The glyph cache compares font << 32 | character, unsigned (DA40).
inline uint16_t FindGlyph(const void* key, const char* tree)
{
    const auto keyOf = [](const char* element) {
        return uint64_t(*reinterpret_cast<const uint32_t*>(element + GlyphFont)) << 32 | *reinterpret_cast<const uint16_t*>(element + GlyphChar);
    };
    return Find<GlyphNodeSize, uint64_t>(tree, key, g_glyphLess, g_glyphGuesses[GuessSlot(keyOf(static_cast<const char*>(key)))], keyOf);
}

struct Widths { int a, b, c; };

// The widths of a cached character, as 98BF2-98C22 reads them; false when the font has not measured it yet.
inline bool CachedWidths(const char* font, wchar_t ch, Widths& out)
{
    const uint32_t key[2] = { static_cast<uint16_t>(ch), 0 };
    const char* tree = font + FontWidths;
    const char* widths = ValidElement(tree, FindAbc(key, tree), AbcNodeSize);
    if (!widths) return false;
    out = { static_cast<signed char>(widths[AbcA]), *reinterpret_cast<const int16_t*>(widths + AbcB), static_cast<signed char>(widths[AbcC]) };
    return true;
}

// GetCharABCWidths.
inline void FastAbc(char* font, int ch, int* a, int* b, int* c)
{
    Widths widths;
    if (!CachedWidths(font, static_cast<wchar_t>(ch), widths)) return g_abc(font, ch, a, b, c);
    *a = widths.a;
    *b = widths.b;
    *c = widths.c;
}

// Which of a page's texture ids a font is drawn with: DEFAULT asks the font manager whether the font is additive (DF3C, E723).
inline size_t TextureIndex(int font, int type)
{
    const int drawType = type != 0 ? type : g_isAdditiveFont(g_fontManager, font) ? 2 : 1;
    return drawType - 1 < 0 ? 0 : (drawType - 1 > 1 ? 1 : drawType - 1);
}

// The coordinates of a cached, rendered glyph as a pointer into the cache's node (E750), and its texture id; nullptr when
// it is not cached, or not rendered yet: its third and fourth coordinates are both zero (or NaN) then (E585).
inline float* CachedGlyph(char* cache, int font, wchar_t ch, size_t textureIndex, int& textureId)
{
    const uint32_t key[2] = { static_cast<uint32_t>(font), static_cast<uint16_t>(ch) };
    const char* tree = cache + CacheGlyphs;
    char* glyph = ValidElement(tree, FindGlyph(key, tree), GlyphNodeSize);
    if (!glyph) return nullptr;
    float* uv = reinterpret_cast<float*>(glyph + GlyphCoords);
    if (!(uv[2] < 0.0f || uv[2] > 0.0f || uv[3] < 0.0f || uv[3] > 0.0f)) return nullptr;
    const uint32_t page = *reinterpret_cast<const uint32_t*>(glyph + GlyphPage);
    textureId = (*reinterpret_cast<int16_t* const*>(cache + CachePages))[size_t(page) * PageTextureIds + textureIndex];
    return uv;
}

// GetTextureForChar for a cached, rendered glyph of a non-bitmap font, as GetTextureForChars answers it.
inline bool FastGlyph(char* cache, int font, int type, wchar_t ch, int* textureId, float** coords)
{
    const size_t textureIndex = TextureIndex(font, type);
    if (!g_isBitmapFont(g_fontManager, font) && g_fontForChar(g_fontManager, font, ch))
        if (float* uv = CachedGlyph(cache, font, ch, textureIndex, *textureId))
        {
            *coords = uv;
            return true;
        }
    return g_glyphs(cache, font, type, &ch, textureId, coords, 1);
}

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// nullptr when the module is the known build, else why not.
inline const char* CheckSite(const unsigned char* module)
{
    if (memcmp(module + RvaAbc, AbcEntry, sizeof AbcEntry) || memcmp(module + RvaGlyphEntry, GlyphEntry, sizeof GlyphEntry))
        return "the glyph lookup entries differ from the known build (or are already rewritten)";
    if (memcmp(module + RvaFontManagerFn, FontManagerFn, sizeof FontManagerFn)) return "the font manager accessor differs from the known build";
    for (const HashedRange& range : Mirrored)
        if (Fnv(module + range.begin, range.end - range.begin) != range.hash) return "the font cache code differs from the known build";
    return nullptr;
}

inline bool Write(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

inline void JumpIndirect(unsigned char* at, const void* target)   // jmp [rip]; dq target: 14 bytes
{
    at[0] = 0xFF; at[1] = 0x25; memset(at + 2, 0, 4);
    memcpy(at + 6, &target, 8);
}

inline bool JumpFrom(unsigned char* site, const unsigned char* stub)
{
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, site, stub);
    return Write(site, jmp.bytes, sizeof jmp.bytes);
}

constexpr size_t AbcStub = 24, GlyphStub = 40;   // in the stub block, after the trampoline
inline unsigned char* g_stubs;                   // the stub block while installed

// In mem (64 bytes, executable, within 2 GB of the module): the trampoline of GetCharABCWidths and a jump stub for
// each fast path; then both entries jump to their stubs.
inline bool HookSite(unsigned char* module, unsigned char* mem)
{
    g_abcLess = reinterpret_cast<LessFn>(module + RvaAbcLess);
    g_glyphLess = reinterpret_cast<LessFn>(module + RvaGlyphLess);
    g_glyphs = reinterpret_cast<GlyphsFn>(module + RvaGlyphs);
    g_fontManager = reinterpret_cast<void* (*)()>(module + RvaFontManagerFn)();
    g_isBitmapFont = reinterpret_cast<FontManagerQuery>(module + RvaIsBitmapFont);
    g_isAdditiveFont = reinterpret_cast<FontManagerQuery>(module + RvaIsAdditiveFont);
    g_fontForChar = reinterpret_cast<FontForCharFn>(module + RvaFontForChar);

    unsigned char* trampoline = mem;                    // the moved bytes, then on at 98B25
    memcpy(trampoline, AbcEntry, sizeof AbcEntry);
    JumpIndirect(trampoline + sizeof AbcEntry, module + RvaAbc + sizeof AbcEntry);
    unsigned char* abcStub = mem + AbcStub;
    unsigned char* glyphStub = mem + GlyphStub;
    JumpIndirect(abcStub, reinterpret_cast<const void*>(&FastAbc));
    JumpIndirect(glyphStub, reinterpret_cast<const void*>(&FastGlyph));
    FlushInstructionCache(GetCurrentProcess(), mem, 64);
    g_abc = reinterpret_cast<AbcFn>(trampoline);
    g_stubs = mem;
    if (!JumpFrom(module + RvaAbc, abcStub)) return false;
    if (JumpFrom(module + RvaGlyphEntry, glyphStub)) return true;
    Write(module + RvaAbc, AbcEntry, sizeof AbcEntry);     // nothing stays rewritten when the install fails
    return false;
}

// nullptr when both entries are the module's again, else why not. An entry that no longer holds our jump is left
// as it is; the other is still restored.
inline const char* Unhook(unsigned char* module)
{
    using namespace enginepatch;
    const Rel32Instruction glyphJump = Rel32(0xE9, module + RvaGlyphEntry, g_stubs + GlyphStub);
    const Rel32Instruction abcJump = Rel32(0xE9, module + RvaAbc, g_stubs + AbcStub);
    const char* glyphs = RestoreWhy(RestoreCode(module + RvaGlyphEntry, glyphJump.bytes, GlyphEntry, sizeof glyphJump.bytes),
                                    "GetTextureForChar's entry was rewritten by another module since");
    const char* widths = RestoreWhy(RestoreCode(module + RvaAbc, abcJump.bytes, AbcEntry, sizeof AbcEntry),
                                    "GetCharABCWidths' entry was rewritten by another module since");
    return glyphs ? glyphs : widths;
}
}
