// Offline test of fontcache.h against the installed vguimatsurface.dll and vgui2.dll.
//
// The game's own font manager, fonts and glyph cache run with real Windows fonts; only the texture dictionary (its pages are kept
// here as pixels) and the file system are stand-ins. A long random script defines fonts, defines them again the same or another way,
// redefines them as the scheme loader does, adds font files, measures and draws. It runs on the game's code first, then with the
// patch, then with the patch and glyphlookup.h, then with fonts drawn ahead. Every width, return value, texture number and
// coordinate, every upload in its order and the pixels of every drawn character have to be the same.
//
// Drawn ahead: a spread of fonts, sizes, weights and flags shows several hundred characters each, once on the game's code alone
// and once after another thread drew them ahead; a mismatch names the font and the character. Fonts of hinted faces, Verdana at
// 57 high among them, have to be left to the game thread, and what Windows draws for them has to stay what it is without us.
#include <windows.h>

#include "fontcache.h"
#include "glyphlookup.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#pragma comment(lib, "gdi32.lib")

namespace
{
int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

const std::string Game = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";

double Milliseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
}

// ---- The texture dictionary -------------------------------------------------------------------------------------------

constexpr int PageSide = 256;
using Page = std::vector<uint32_t>;
std::map<int, Page> g_pages;
int g_nextTexture, g_uploads;
uint64_t g_uploadHash;   // of all uploads in their order

int CreateTextureId(void*, bool) { return g_nextTexture++; }
void DestroyTextureId(void*, int id)
{
    g_pages.erase(id);
}
void SetWholeTexture(void*, int id, const uint32_t* pixels, int wide, int tall, int, int, bool)
{
    g_pages[id].assign(pixels, pixels + wide * tall);
}
void SetPartOfTexture(void*, int id, int x, int y, const uint32_t* pixels, int wide, int tall)
{
    g_uploads++;
    for (const int value : { id, x, y, wide, tall }) g_uploadHash = (g_uploadHash ^ static_cast<uint32_t>(value)) * 1099511628211ull;
    g_uploadHash = (g_uploadHash ^ enginepatch::Fnv1a(reinterpret_cast<const unsigned char*>(pixels), static_cast<size_t>(wide) * tall * 4)) * 1099511628211ull;
    Page& page = g_pages.at(id);
    for (int row = 0; row < tall; row++) std::copy_n(pixels + row * wide, wide, page.begin() + (y + row) * PageSide + x);
}
void Unexpected() { Check(false, "a function of the texture dictionary or file system that the font cache does not use"); }

// ---- The file system --------------------------------------------------------------------------------------------------

const char* FullPath(void*, const char* file, char* path, int size) { strcpy_s(path, static_cast<size_t>(size), file); return path; }
void GetLocalCopy(void*, const char*) {}
bool TrueCaseName(void*, const char*, char*, int) { return true; }

void* g_dictionaryTable[32];
void* g_fileSystemTable[160];
void** g_fileSystem = g_fileSystemTable;

// ---- The module -------------------------------------------------------------------------------------------------------

constexpr size_t RvaFontManager = 0x11F530, RvaSurface = 0x122BB0, RvaCache = 0x1330C0, RvaDictionary = 0x11C048, RvaFileSystem = 0x1479E8, SurfaceBoundTexture = 0x3D8;

unsigned char* g_surface;
unsigned char* g_vgui;

template <class Function>
Function* Surface(size_t rva) { return reinterpret_cast<Function*>(g_surface + rva); }
void* SurfaceObject() { return g_surface + RvaSurface; }
char* Cache() { return reinterpret_cast<char*>(g_surface + RvaCache); }
void* FontManager() { return g_surface + RvaFontManager; }

int CreateFontNumber() { return Surface<int(void*)>(0x11BC0)(SurfaceObject()); }
void EmptyCache() { Surface<void(void*)>(0x17210)(SurfaceObject()); }          // what the client calls after surface.CreateFont
void GiveBackTextures() { Surface<void(void*)>(0x17260)(SurfaceObject()); }    // what the menu calls when the player left a map
void DeleteGlyphs() { Surface<void(char*)>(0xDA70)(Cache()); }
void DeleteFonts() { Surface<void(void*)>(0x97280)(FontManager()); }           // every font object, with its device context

struct FontDefinition
{
    const char* face;
    int tall, weight, blur, scanlines, flags;
    bool extended;
};

bool DefineFont(int font, const FontDefinition& d)   // as surface.CreateFont, which empties the cache only on success
{
    return Surface<bool(void*, int, const char*, int, int, int, int, int, bool)>(0x1BAA0)(SurfaceObject(), font, d.face, d.tall, d.weight, d.blur, d.scanlines, d.flags, d.extended);
}
bool DefineSchemeFont(int font, const FontDefinition& d, int first, int last)   // as the scheme loader, which never empties it
{
    return Surface<bool(void*, int, const char*, int, int, int, int, int, int, int)>(0x1BA60)(SurfaceObject(), font, d.face, d.tall, d.weight, d.blur, d.scanlines, d.flags, first, last);
}
const std::string AddedFiles[] = {
    Game + "garrysmod\\resource\\fonts\\Roboto-Regular.ttf",
    Game + "garrysmod\\resource\\fonts\\Roboto-Bold.ttf",
    Game + "garrysmod\\resource\\fonts\\coolvetica.ttf",
    Game + "garrysmod\\resource\\fonts\\Roboto-Thin.ttf",          // "Roboto Th": no glyph of it has a hinting program
    Game + "garrysmod\\resource\\fonts\\Roboto-ThinItalic.ttf",
    Game + "garrysmod\\resource\\fonts\\no such file.ttf",
};
constexpr size_t RegularFile = 0, BoldFile = 1, CoolveticaFile = 2, ThinFile = 3, ThinItalicFile = 4;

bool AddFontFile(size_t number)
{
    fontcache::AddFontFileFn add;
    memcpy(&add, g_surface + fontcache::RvaSurfaceAddFileSlot, sizeof add);
    return add(SurfaceObject(), nullptr, AddedFiles[number].c_str());
}

// The state of a new game: no glyphs, no fonts, no added files. The font numbers stay, as in the module.
void Reset()
{
    DeleteGlyphs();
    DeleteFonts();
    for (const std::string& file : AddedFiles)
        while (RemoveFontResourceExA(file.c_str(), FR_PRIVATE, nullptr)) {}
    GiveBackTextures();
    g_pages.clear();
    g_nextTexture = g_uploads = 0;
    g_uploadHash = 0;
}

// ---- What a script sees -----------------------------------------------------------------------------------------------

class Trace
{
public:
    void Add(uint64_t value) { hash_ = (hash_ ^ value) * 1099511628211ull; }
    void EndStep() { steps_.push_back(hash_); }
    size_t FirstDifference(const Trace& other) const
    {
        const auto [mine, theirs] = std::mismatch(steps_.begin(), steps_.end(), other.steps_.begin(), other.steps_.end());
        return mine == steps_.end() && theirs == other.steps_.end() ? SIZE_MAX : static_cast<size_t>(mine - steps_.begin());
    }
    size_t Steps() const { return steps_.size(); }

private:
    uint64_t hash_ = 14695981039346656037ull;
    std::vector<uint64_t> steps_;
};

void DrawCharacter(Trace& trace, int font, wchar_t character)
{
    int texture = -1;
    float* corners = nullptr;
    const bool drawn = Surface<bool(char*, int, int, wchar_t, int*, float**)>(0xDEC0)(Cache(), font, 0, character, &texture, &corners);
    trace.Add(drawn);
    if (!drawn) return;
    trace.Add(static_cast<uint32_t>(texture));
    for (int i = 0; i < 4; i++) trace.Add(static_cast<uint64_t>(corners[i] * 65536.0f));
    trace.Add(g_uploadHash);
    const int left = static_cast<int>(corners[0] * PageSide), top = static_cast<int>(corners[1] * PageSide);
    const int right = static_cast<int>(corners[2] * PageSide), bottom = static_cast<int>(corners[3] * PageSide);
    const Page& page = g_pages.at(texture);
    for (int y = top; y < bottom; y++)
        for (int x = left; x < right; x++) trace.Add(page[static_cast<size_t>(y * PageSide + x)]);
}

void MeasureCharacter(Trace& trace, int font, wchar_t character)
{
    void* const face = Surface<void*(void*, int, wchar_t)>(0x97990)(FontManager(), font, character);
    trace.Add(face != nullptr);
    if (!face) return;
    int a = 0, b = 0, c = 0;
    constexpr size_t WidthsSlot = 4;
    reinterpret_cast<void (*)(void*, int, int*, int*, int*)>((*static_cast<void***>(face))[WidthsSlot])(face, character, &a, &b, &c);
    trace.Add(static_cast<uint32_t>(a));
    trace.Add(static_cast<uint32_t>(b));
    trace.Add(static_cast<uint32_t>(c));
}

// Until the other thread has drawn every font it was given. `eachWait` is called while it has not. A thread that hangs ends the
// test here: removing the patch would wait for it for ever.
template <class EachWait>
void WaitForAhead(EachWait eachWait)
{
    constexpr double MostMs = 60000;
    for (const double start = Milliseconds(); !fontcache::g_ahead->Idle(); Sleep(1))
    {
        eachWait();
        if (Milliseconds() - start < MostMs) continue;
        std::printf("  FAIL: the other thread does not finish its fonts\nfont cache: FAILED\n");
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 1);
    }
}
void WaitForAhead()
{
    WaitForAhead([] {});
}

// Whether Windows has the face. A case about a face that it does not have is left out, and says so.
bool HasFace(const char* face)
{
    const HDC context = CreateCompatibleDC(nullptr);
    const HFONT font = CreateFontA(24, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, face);
    char found[LF_FACESIZE]{};
    SelectObject(context, font);
    GetTextFaceA(context, LF_FACESIZE, found);
    DeleteDC(context);
    DeleteObject(font);
    if (!_stricmp(found, face)) return true;
    std::printf("  SKIPPED: \"%s\" is not installed\n", face);
    return false;
}

// ---- The random script ------------------------------------------------------------------------------------------------

enum Flags { Italic = 1, Underline = 2, Strikeout = 4, Symbol = 8, Antialias = 0x10, Rotary = 0x40, DropShadow = 0x80, Additive = 0x100, Outline = 0x200 };

FontDefinition RandomDefinition(std::mt19937& random)
{
    static const char* const faces[] = { "Arial", "Tahoma", "Verdana", "Roboto", "Roboto", "Roboto Th", "Roboto Th", "Coolvetica", "Marlett", "Webdings", "MS Gothic", "Courier New",
                                         "Segoe UI Symbol", "no such face", "" };
    static const int flags[] = { Antialias, Antialias, Antialias | Additive, Antialias | Outline, DropShadow, Italic | Underline, Antialias | Rotary, Symbol, Strikeout | Antialias, 0 };
    static const int weights[] = { 0, 400, 500, 700, 800 };
    return { faces[random() % std::size(faces)], static_cast<int>(4 + random() % 60), weights[random() % std::size(weights)],
             random() % 5 ? 0 : static_cast<int>(random() % 4), random() % 6 ? 0 : 2, flags[random() % std::size(flags)], random() % 3 == 0 };
}

wchar_t RandomCharacter(std::mt19937& random)
{
    const auto kind = random() % 20;
    if (kind < 16) return static_cast<wchar_t>(32 + random() % 96);
    if (kind == 16) return static_cast<wchar_t>(random() % 32);
    if (kind == 17) return static_cast<wchar_t>(0xA0 + random() % 0x60);
    if (kind == 18) return static_cast<wchar_t>(0x410 + random() % 0x40);
    return static_cast<wchar_t>(random() % 0x10000);
}

constexpr int ScriptFonts = 20, ScriptSteps = 3000, Scripts = 8;

// With `waitForAhead`, the script goes on after a font definition only when the other thread has drawn what it was given: the
// characters drawn next are then found drawn ahead. Without the patch there is nothing to wait for.
Trace RunScript(const std::vector<int>& fonts, unsigned seed, bool waitForAhead = false)
{
    Reset();
    std::mt19937 random(seed);
    std::vector<FontDefinition> last(fonts.size(), FontDefinition{ "Arial", 20, 400, 0, 0, Antialias, false });
    Trace trace;
    trace.Add(AddFontFile(ThinFile));
    for (int step = 0; step < ScriptSteps; step++)
    {
        const auto action = random() % 100;
        const size_t index = random() % fonts.size();
        const int font = random() % 200 ? fonts[index] : 100000;   // now and then a number that no font has
        if (action < 5)
        {
            const FontDefinition definition = random() % 2 ? last[index] : RandomDefinition(random);
            last[index] = definition;
            const bool defined = DefineFont(font, definition);
            trace.Add(defined);
            if (defined) EmptyCache();
        }
        else if (action < 8)
        {
            const FontDefinition definition = random() % 3 ? RandomDefinition(random) : last[index];
            const bool wholeRange = random() % 2;
            trace.Add(DefineSchemeFont(font, definition, wholeRange ? 0 : 32, wholeRange ? 0 : 200));
            last[index] = definition;
        }
        else if (action == 8 && random() % 8 == 0) trace.Add(AddFontFile(random() % std::size(AddedFiles)));
        else if (action == 9 && random() % 20 == 0) GiveBackTextures();
        else
            for (auto characters = random() % 12; characters > 0; characters--)
            {
                const wchar_t character = RandomCharacter(random);
                if (action < 40) MeasureCharacter(trace, font, character);
                else DrawCharacter(trace, font, character);
            }
        if (waitForAhead && action < 8) WaitForAhead();
        trace.EndStep();
    }
    return trace;
}

// ---- The patch --------------------------------------------------------------------------------------------------------

unsigned char* g_lookupStubs;

void Install(bool drawAhead = false)
{
    Check(!fontcache::CheckSite(g_surface, g_vgui) && !fontcache::Hook(g_surface, g_vgui, drawAhead), "the patch goes in");
}
void Remove()
{
    Check(fontcache::CheckSite(g_surface, g_vgui) != nullptr, "a patched module is not patched again");
    Check(!fontcache::Unhook() && !fontcache::CheckSite(g_surface, g_vgui) && !fontcache::CheckAheadSite(g_surface), "removal restores both modules");
}

uint64_t DrawnByWindows() { return fontcache::g_report.drawn; }
uint64_t TakenFromAhead() { return fontcache::g_report.taken; }

void TestScripts(const std::vector<int>& fonts)
{
    const auto expectSame = [&fonts](const Trace& game, unsigned seed, const char* with, bool waitForAhead = false)
    {
        const size_t difference = game.FirstDifference(RunScript(fonts, seed, waitForAhead));
        Check(difference == SIZE_MAX, "a script sees what the game gives");
        if (difference != SIZE_MAX) std::printf("    %s, script %u: step %zu of %zu\n", with, seed, difference, game.Steps());
    };
    int uploads = 0;
    uint64_t drawn = 0, taken = 0;
    for (unsigned seed = 1; seed <= Scripts; seed++)
    {
        const Trace game = RunScript(fonts, seed);
        uploads += g_uploads;
        expectSame(game, seed, "the game again");
        Install();
        const uint64_t before = DrawnByWindows();
        expectSame(game, seed, "patched");
        drawn += DrawnByWindows() - before;
        Remove();
        Check(!glyphlookup::CheckSite(g_surface) && glyphlookup::HookSite(g_surface, g_lookupStubs), "the glyph lookups go in");
        Install();
        expectSame(game, seed, "patched, with the glyph lookups");
        Remove();
        Install(true);
        const uint64_t takenBefore = TakenFromAhead();
        expectSame(game, seed, "patched, with the glyph lookups and fonts drawn ahead", true);
        taken += TakenFromAhead() - takenBefore;
        Remove();
        Check(!glyphlookup::Unhook(g_surface), "the glyph lookups are restored");
        Install(true);
        expectSame(game, seed, "patched, with fonts drawn ahead while the script goes on");
        Remove();
    }
    Check(drawn < static_cast<uint64_t>(uploads), "fewer characters are drawn by Windows");
    Check(taken > 0, "the scripts show characters that were drawn ahead");
    std::printf("  scripts: %d of %d steps each, characters drawn by Windows %d -> %llu; with fonts drawn ahead %llu came from the other thread\n",
                Scripts, ScriptSteps, uploads, drawn, taken);
}

// ---- The cases one by one ---------------------------------------------------------------------------------------------

constexpr FontDefinition Plain = { "Arial", 24, 400, 0, 0, Antialias, false }, Bold = { "Arial", 24, 800, 0, 0, Antialias, false };

uint64_t DrawnFor(int font, const wchar_t* text)
{
    Trace trace;
    const uint64_t before = DrawnByWindows();
    for (; *text; text++) DrawCharacter(trace, font, *text);
    return DrawnByWindows() - before;
}

void CreateFontLikeLua(int font, const FontDefinition& definition)
{
    if (DefineFont(font, definition)) EmptyCache();
}

void TestCases(const std::vector<int>& fonts)
{
    Reset();
    Install();
    Check(!fontcache::g_ahead, "without its option nothing is drawn ahead");
    const int first = fonts[0], second = fonts[1];
    CreateFontLikeLua(first, Plain);
    Check(DrawnFor(first, L"abcd") == 4, "new characters are drawn");
    CreateFontLikeLua(second, Bold);
    Check(DrawnFor(first, L"abcd") == 0, "a new font leaves the others' pixels");
    CreateFontLikeLua(first, Plain);
    Check(DrawnFor(first, L"abcd") == 0, "a font defined as before keeps its pixels");
    Check(DrawnFor(second, L"abcd") == 4, "another font has its own");
    CreateFontLikeLua(first, Bold);
    Check(DrawnFor(first, L"abcd") == 0, "a font redefined as another one has that one's");
    AddFontFile(RegularFile);
    EmptyCache();
    Check(DrawnFor(first, L"abcd") == 4, "an added font file has every font drawn again");
    Remove();
}

// The bold file changes what an existing "Roboto" font draws. Without the two hooks on added files the old pixels would show.
void TestAddedFile(const std::vector<int>& fonts)
{
    const auto drawBeforeAndAfter = [&fonts]
    {
        Trace trace;
        CreateFontLikeLua(fonts[0], { "Roboto", 40, 700, 0, 0, Antialias, false });
        for (const wchar_t character : { L'a', L'R', L'8' }) DrawCharacter(trace, fonts[0], character);
        trace.EndStep();
        AddFontFile(BoldFile);
        EmptyCache();
        for (const wchar_t character : { L'a', L'R', L'8' }) DrawCharacter(trace, fonts[0], character);
        trace.EndStep();
        return trace;
    };
    const auto withRegularFace = [&] { Reset(); AddFontFile(RegularFile); return drawBeforeAndAfter(); };
    const Trace game = withRegularFace();
    Install();
    Check(game.FirstDifference(withRegularFace()) == SIZE_MAX, "a font looks as in the game after its bold file came");
    for (size_t i : { 1, 2 }) Check(fontcache::g_patches[i].Undo() == enginepatch::Restore::Done, "the hooks on added files go out");
    Check(game.FirstDifference(withRegularFace()) == 1, "without them the old pixels are noticed");
    for (size_t i : { 1, 2 }) fontcache::g_patches[i].Apply();
    Remove();
}

// Windows uses a deleted context's handle number for a font made later: our drawing is asked with font objects made here.
void TestReusedContexts()
{
    constexpr int Fonts = 300, Side = 40;
    std::map<HDC, int> uses;
    int reused = 0, kept = 0;
    bool right = true;
    fontcache::g_kept = new fontcache::PixelStore;
    fontcache::g_deleteDc = &DeleteDC;
    static int drawing;
    fontcache::g_draw = [](const char*, wchar_t, int wide, int tall, std::byte* rgba) { std::fill_n(rgba, wide * tall * 4, static_cast<std::byte>(1 + drawing % 255)); };
    for (drawing = 0; drawing < Fonts; drawing++)
    {
        const HDC context = CreateCompatibleDC(nullptr);
        char font[64]{};
        memcpy(font + fontcache::FontContext, &context, sizeof context);
        for (int again = 0; again < 2; again++)
        {
            std::vector<std::byte> pixels(Side * Side * 4);
            const uint64_t before = fontcache::g_report.repeated;
            fontcache::DrawCharacter(font, L'W', Side, Side, pixels.data());
            kept += fontcache::g_report.repeated != before;
            right &= pixels.front() == static_cast<std::byte>(1 + drawing % 255) && pixels.back() == pixels.front();
        }
        reused += ++uses[context] > 1;
        fontcache::DeleteFontContext(context);
    }
    delete std::exchange(fontcache::g_kept, nullptr);
    Check(reused > 0, "Windows used a context's number again");
    Check(right && kept == Fonts, "a context's pixels are its own font's");
}

void TestBounds()
{
    using fontcache::PixelStore;
    constexpr size_t PictureBytes = 256 * 256 * 4;
    constexpr uint64_t Pictures = 4 * PixelStore::MaxGenerationBytes / PictureBytes;
    PixelStore store;
    const HDC context = reinterpret_cast<HDC>(1), other = reinterpret_cast<HDC>(2);
    bool alwaysThere = true;
    size_t most = 0;
    store.Keep(other, 0, std::vector<std::byte>(16, std::byte{ 7 }));
    for (uint64_t i = 0; i < Pictures; i++)
    {
        store.Keep(context, i, std::vector<std::byte>(PictureBytes, static_cast<std::byte>(i)));
        const auto* used = store.Find(other, 0);
        alwaysThere &= used && used->size() == 16 && used->front() == std::byte{ 7 };
        most = std::max(most, store.Bytes());
    }
    Check(alwaysThere, "pixels that are asked for stay");
    Check(most <= 2 * PixelStore::MaxGenerationBytes, "the memory is bounded");
    const auto* newest = store.Find(context, Pictures - 1);
    Check(!store.Find(context, 0) && newest && newest->back() == static_cast<std::byte>(Pictures - 1), "the oldest go, the newest stay");
    store.DropFont(context);
    Check(!store.Find(context, Pictures - 1) && store.Find(other, 0), "a font is dropped alone");
}

// The freeze: a full HUD on the screen, then one surface.CreateFont, then the next frame's text. The uploads are not in these times.
void MeasureCreateFont(const std::vector<int>& fonts)
{
    const auto frame = [&fonts]
    {
        const double start = Milliseconds();
        for (size_t font = 0; font + 1 < fonts.size(); font++)
            for (wchar_t character = 33; character < 100; character++)
            {
                int texture;
                float* corners;
                Surface<bool(char*, int, int, wchar_t, int*, float**)>(0xDEC0)(Cache(), fonts[font], 0, character, &texture, &corners);
            }
        return Milliseconds() - start;
    };
    const auto afterCreateFont = [&]
    {
        Reset();
        for (size_t font = 0; font + 1 < fonts.size(); font++) CreateFontLikeLua(fonts[font], { "Verdana", 14 + static_cast<int>(font) * 2, 500, 0, 0, Antialias, false });
        frame();
        CreateFontLikeLua(fonts.back(), Bold);
        return frame();
    };
    const double gameFrame = afterCreateFont();
    Install();
    const double ourFrame = afterCreateFont();
    Remove();
    std::printf("  text after a CreateFont, %zu characters on the screen: %.1f -> %.1f ms\n",
                (fonts.size() - 1) * 67, gameFrame, ourFrame);
}

// ---- Drawn ahead: which fonts ------------------------------------------------------------------------------------------

void TestGlyphPrograms()
{
    const auto none = [](std::initializer_list<unsigned> bytes)
    {
        std::vector<std::byte> glyph;
        for (const unsigned value : bytes) glyph.push_back(static_cast<std::byte>(value));
        return fontcache::GlyphHasNoProgram(glyph.data(), glyph.size());
    };
    // Two bytes for the number of contours (FFFF: made of other glyphs), eight for the bounds; then the glyph's own part.
    Check(none({ 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, /* last point */ 0, 2, /* program */ 0, 0, /* points */ 1, 1, 1 }), "a glyph without a program");
    Check(!none({ 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, /* program */ 0, 2, 0xB0, 0x00, 1, 1, 1 }), "a glyph with a program");
    Check(none({ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* program */ 0, 0 }), "a glyph without contours");
    Check(!none({ 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 }) && !none({ 0, 1, 0, 0, 0 }), "a glyph that is cut short counts as one with a program");
    Check(none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, /* flags */ 0x00, 0x00, /* glyph */ 0, 5, /* place */ 1, 2 }), "a glyph of one other glyph");
    Check(none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, /* flags: program */ 0x01, 0x00, 0, 5, 1, 2, /* program */ 0, 0 }), "a composite glyph with an empty program");
    Check(!none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0, 5, 1, 2, /* program */ 0, 4, 1, 2, 3, 4 }), "a composite glyph with a program");
    Check(none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, /* flags: words, more */ 0x00, 0x21, 0, 5, 0, 1, 0, 2,
                 /* flags: program, one scale */ 0x01, 0x08, 0, 6, 1, 2, 0x40, 0x00, /* program */ 0, 0 }), "two other glyphs, the second scaled");
    Check(!none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x21, 0, 5, 0, 1, 0, 2, 0x01, 0x08, 0, 6, 1, 2, 0x40, 0x00, /* program */ 0, 1, 0xB0 }),
          "two other glyphs and a program");
    Check(none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, /* flags: matrix */ 0x00, 0x80, 0, 5, 1, 2, 0x40, 0, 0, 0, 0, 0, 0x40, 0 }), "another glyph with a matrix");
    Check(!none({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, /* flags: more */ 0x00, 0x20, 0, 5, 1, 2, 0x00 }), "a composite glyph that is cut short");
}

bool FaceHasNoPrograms(const char* face, int weight, bool italic)
{
    const HDC context = CreateCompatibleDC(nullptr);
    const HFONT font = CreateFontA(24, 0, 0, 0, weight, italic, 0, 0, ANSI_CHARSET, OUT_TT_ONLY_PRECIS, 0, ANTIALIASED_QUALITY, 0, face);
    SelectObject(context, font);
    const bool none = fontcache::HasNoGlyphPrograms(context);
    DeleteDC(context);
    DeleteObject(font);
    return none;
}

void TestFaces()
{
    Reset();
    for (const size_t file : { RegularFile, ThinFile, ThinItalicFile }) AddFontFile(file);
    Check(FaceHasNoPrograms("Roboto Th", 400, false) && FaceHasNoPrograms("Roboto Th", 700, false) && FaceHasNoPrograms("Roboto Th", 400, true),
          "the game's thin Roboto has no glyph programs");
    Check(!FaceHasNoPrograms("Roboto", 400, false), "the game's regular Roboto is told as a hinted face");
    for (const char* face : { "Verdana", "Arial" })
        if (HasFace(face)) Check(!FaceHasNoPrograms(face, 400, false), "a hinted face of Windows is told");
    if (HasFace("MS Gothic")) Check(!FaceHasNoPrograms("MS Gothic", 400, false), "a face of a collection is left alone");
    Reset();
}

// ---- Drawn ahead: the same text ---------------------------------------------------------------------------------------

// Windows keeps the fonts it has set up lately, with their widths, for every program on the desktop. 64 fonts it has not seen push
// a test's fonts out, so that a run begins like a game that makes its fonts for the first time. Made, measured and drawn with as
// 987E0, 98B20 and 98E60 do it; the sizes are drawn by lot from more than a run goes through.
void ForgetFonts()
{
    constexpr int Fonts = 64, SmallestTall = 200, Talls = 1000;
    static const char* const faces[] = { "Georgia", "Calibri", "Consolas", "Cambria", "Candara", "Constantia" };
    static constexpr MAT2 unchanged = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
    static std::mt19937 random(std::random_device{}());
    for (int i = 0; i < Fonts; i++)
    {
        const HDC context = CreateCompatibleDC(nullptr);
        const HFONT font = CreateFontA(SmallestTall + static_cast<int>(random() % Talls), 0, 0, 0, random() % 2 ? FW_NORMAL : FW_BOLD, random() % 2, 0, 0, ANSI_CHARSET,
                                       OUT_TT_ONLY_PRECIS, 0, ANTIALIASED_QUALITY, 0, faces[i % std::size(faces)]);
        BITMAPINFO bitmap{};
        bitmap.bmiHeader = { sizeof bitmap.bmiHeader, 8, -8, 1, 32, BI_RGB };
        void* bits;
        const HBITMAP pixels = CreateDIBSection(context, &bitmap, DIB_RGB_COLORS, &bits, nullptr, 0);
        TEXTMETRICA metrics;
        ABC widths;
        GLYPHMETRICS glyph;
        SelectObject(context, font);
        GetTextMetricsA(context, &metrics);
        SelectObject(context, pixels);
        GetCharABCWidthsW(context, L'A', L'A', &widths);
        const DWORD size = GetGlyphOutlineW(context, L'A', GGO_GRAY8_BITMAP, &glyph, 0, nullptr, &unchanged);
        std::vector<std::byte> outline(size == GDI_ERROR ? 0 : size);
        GetGlyphOutlineW(context, L'A', GGO_GRAY8_BITMAP, &glyph, static_cast<DWORD>(outline.size()), outline.data(), &unchanged);
        DeleteDC(context);
        DeleteObject(pixels);
        DeleteObject(font);
    }
}

// What a server shows: a tab, a space, ASCII, the Western European letters and signs, Greek, Cyrillic and a few signs above them.
const std::vector<wchar_t>& ShownCharacters()
{
    static const std::vector<wchar_t> shown = []
    {
        std::vector<wchar_t> characters = { L'\t', L' ', 0x7F };
        const auto add = [&characters](int first, int last) { for (int character = first; character <= last; character++) characters.push_back(static_cast<wchar_t>(character)); };
        add(0x21, 0x7E);
        add(0xA0, 0xFF);
        add(0x391, 0x3C9);
        add(0x410, 0x44F);
        for (const int sign : { 0x2013, 0x2022, 0x2026, 0x20AC, 0x2122, 0x2192, 0xF004 }) characters.push_back(static_cast<wchar_t>(sign));
        return characters;
    }();
    return shown;
}

// As text drawing does it: the width is asked for before the character is drawn. Windows gives the widths the first time, the font
// its own the second time.
void Show(Trace& trace, int font, wchar_t character)
{
    MeasureCharacter(trace, font, character);
    DrawCharacter(trace, font, character);
    MeasureCharacter(trace, font, character);
    trace.EndStep();
}

void ShowText(Trace& trace, int font, size_t first, size_t end)
{
    for (size_t i = first; i < end; i++) Show(trace, font, ShownCharacters()[i]);
}

struct Counts
{
    uint64_t taken, ahead, fontsAhead, fontsLeft;
};
Counts Count()
{
    const fontcache::Report& report = fontcache::g_report;
    return { report.taken, report.ahead, report.fontsAhead, report.fontsLeft };
}

enum class Pace
{
    Game,        // without the patch
    Waited,      // with fonts drawn ahead; the text is shown when the other thread is done
    Meanwhile,   // the text is shown while the other thread draws
};

struct Shown
{
    Trace trace;
    uint64_t fontsAhead = 0, fontsLeft = 0;   // of the two fonts of the face and the two of "Tahoma" that come with them
    uint64_t ahead = 0;                       // characters the other thread drew for them
    uint64_t takenFirst = 0, takenSecond = 0;
};

constexpr FontDefinition Seed = { "Arial", 13, 400, 0, 0, Antialias, true };
constexpr int FirstFontTaller = 5;
constexpr size_t FirstPart = 3;   // a third of the text: the tab, the space and ASCII are in it

// What the other thread has for the game at the least when it drew a font of the game's thin Roboto: of a whole text the 94 of
// ASCII and the 95 from A1h to FFh, of the text after its first third the 86 from AAh on. A font that is not extended shows nothing
// above FFh, and of the characters above ASCII only the 128 lowest are drawn ahead. Some less is asked for here.
constexpr uint64_t WholeTextAhead = 170, RestOfTextAhead = 75, AsciiAhead = 90;

// A game that makes two fonts of a face and shows the whole text in both. A hinted font before them has shown the characters above
// ASCII, so that the other thread counts them among the likely ones. The first font is the first of its face: Windows draws a third
// of the text for the game, which judges the face on the way; the rest can come from the other thread. The second font, the one
// the definition asks for, is given to the other thread when it is made. With each font the game makes one of "Tahoma" for the
// characters the font has no glyph for, here the tab among others.
Shown ShowTwoFonts(const std::vector<int>& fonts, const FontDefinition& definition, Pace pace)
{
    const std::vector<wchar_t>& characters = ShownCharacters();
    const size_t part = characters.size() / FirstPart;
    const bool patched = pace != Pace::Game;
    Reset();
    ForgetFonts();
    for (const size_t file : { RegularFile, BoldFile, CoolveticaFile, ThinFile, ThinItalicFile }) AddFontFile(file);
    if (patched) Install(true);

    Shown shown;
    CreateFontLikeLua(fonts[0], Seed);
    for (const wchar_t character : characters)
        if (character > L'~') DrawCharacter(shown.trace, fonts[0], character);
    shown.trace.EndStep();
    const Counts afterSeed = Count();

    FontDefinition first = definition;
    first.tall += FirstFontTaller;
    CreateFontLikeLua(fonts[1], first);
    ShowText(shown.trace, fonts[1], 0, part);
    if (patched) WaitForAhead();
    const Counts afterJudging = Count();
    ShowText(shown.trace, fonts[1], part, characters.size());
    const Counts afterFirst = Count();

    CreateFontLikeLua(fonts[2], definition);
    if (pace == Pace::Waited) WaitForAhead();
    ShowText(shown.trace, fonts[2], 0, part);
    if (pace == Pace::Meanwhile) Sleep(static_cast<DWORD>(fontcache::DrawAhead::QuietMs) + 30);
    ShowText(shown.trace, fonts[2], part, characters.size());
    if (patched) WaitForAhead();
    const Counts atEnd = Count();
    if (patched) Remove();

    shown.fontsAhead = atEnd.fontsAhead - afterSeed.fontsAhead;
    shown.fontsLeft = atEnd.fontsLeft - afterSeed.fontsLeft;
    shown.ahead = atEnd.ahead - afterSeed.ahead;
    shown.takenFirst = afterFirst.taken - afterJudging.taken;
    shown.takenSecond = atEnd.taken - afterFirst.taken;
    return shown;
}

enum class Expect
{
    Ahead,    // a face without glyph programs that comes with the game
    Left,     // a hinted face
    Either,   // a face that Windows may not have, or that it may not pick
};
struct Spread
{
    FontDefinition font;
    Expect expect;
};
const Spread Spreads[] = {
    { { "Roboto Th", 11, 400, 0, 0, Antialias, true }, Expect::Ahead },
    { { "Roboto Th", 16, 0, 0, 0, Antialias, false }, Expect::Ahead },
    { { "Roboto Th", 24, 500, 0, 0, Antialias | Additive, true }, Expect::Ahead },
    { { "Roboto Th", 37, 700, 0, 0, Antialias, true }, Expect::Ahead },
    { { "Roboto Th", 57, 400, 0, 0, Antialias, true }, Expect::Ahead },
    { { "Roboto Th", 64, 900, 0, 0, Antialias, false }, Expect::Ahead },
    { { "Roboto Th", 20, 400, 0, 0, 0, true }, Expect::Ahead },
    { { "Roboto Th", 33, 700, 0, 0, 0, true }, Expect::Ahead },
    { { "Roboto Th", 28, 400, 0, 0, Antialias | Italic, true }, Expect::Ahead },
    { { "Roboto Th", 41, 800, 0, 0, Antialias | Italic, true }, Expect::Ahead },
    { { "Roboto Th", 22, 400, 0, 0, Antialias | Underline, true }, Expect::Ahead },
    { { "Roboto Th", 30, 400, 0, 0, Italic | Underline, false }, Expect::Ahead },
    { { "Roboto Th", 26, 400, 0, 0, Antialias | Strikeout, true }, Expect::Ahead },
    { { "Roboto Th", 32, 400, 0, 0, Antialias | Outline, true }, Expect::Ahead },
    { { "Roboto Th", 19, 700, 0, 0, Outline, true }, Expect::Ahead },
    { { "Roboto Th", 36, 400, 0, 0, Antialias | DropShadow, true }, Expect::Ahead },
    { { "Roboto Th", 25, 400, 0, 0, DropShadow, false }, Expect::Ahead },
    { { "Roboto Th", 30, 400, 2, 0, Antialias, true }, Expect::Ahead },
    { { "Roboto Th", 44, 500, 5, 0, Antialias, true }, Expect::Ahead },
    { { "Roboto Th", 21, 400, 1, 0, Antialias | Outline | DropShadow, true }, Expect::Ahead },
    { { "Roboto Th", 23, 400, 3, 0, Antialias | Underline | DropShadow, true }, Expect::Ahead },
    { { "Roboto Th", 34, 400, 0, 2, Antialias, true }, Expect::Ahead },
    { { "Roboto Th", 40, 700, 3, 3, Antialias | Additive, true }, Expect::Ahead },
    { { "Roboto Th", 29, 400, 0, 0, Antialias | Rotary, true }, Expect::Ahead },
    { { "Roboto Th", 27, 400, 0, 0, Symbol, true }, Expect::Either },
    { { "Ink Free", 30, 400, 0, 0, Antialias, true }, Expect::Either },
    { { "Ink Free", 18, 700, 1, 0, Antialias | Outline, true }, Expect::Either },
    { { "Verdana", 57, 400, 0, 0, Antialias, true }, Expect::Left },   // draws another '8' once the yen sign was drawn
    { { "Verdana", 57, 0, 0, 0, Antialias, true }, Expect::Left },
    { { "Verdana", 57, 500, 0, 0, Antialias, true }, Expect::Left },
    { { "Verdana", 20, 400, 0, 0, Antialias, true }, Expect::Left },
    { { "Trebuchet MS", 38, 700, 0, 0, Antialias | Italic, true }, Expect::Left },
    { { "Arial", 24, 400, 0, 0, Antialias, true }, Expect::Left },
    { { "Tahoma", 16, 700, 0, 0, 0, true }, Expect::Left },
    { { "Roboto", 32, 400, 2, 0, Antialias, true }, Expect::Left },
    { { "Coolvetica", 40, 400, 0, 0, Antialias | Outline, true }, Expect::Left },
    { { "MS Gothic", 24, 400, 0, 0, Antialias, true }, Expect::Left },
};

void TestDrawnAhead(const std::vector<int>& fonts)
{
    const size_t characters = ShownCharacters().size();
    const auto expectSame = [characters](const Shown& game, const Shown& ours, const FontDefinition& d, const char* how)
    {
        const size_t step = game.trace.FirstDifference(ours.trace);
        Check(step == SIZE_MAX, "text is the game's text");
        if (step == SIZE_MAX) return;
        std::printf("    \"%s\" %d high, weight %d, blur %d, scanlines %d, flags 0x%X%s, %s: ", d.face, d.tall, d.weight, d.blur, d.scanlines, d.flags, d.extended ? ", extended" : "", how);
        if (step == 0) std::printf("the font shown before them\n");
        else std::printf("the %s font of the face, character U+%04X\n", step <= characters ? "first" : "second", static_cast<unsigned>(ShownCharacters()[(step - 1) % characters]));
    };
    uint64_t taken = 0, ahead = 0;
    int facesAhead = 0, facesLeft = 0, number = 0;
    for (const Spread& spread : Spreads)
    {
        const Shown game = ShowTwoFonts(fonts, spread.font, Pace::Game);
        if (!HasFace(spread.font.face)) continue;   // asked here, where the game's files are added
        const Shown waited = ShowTwoFonts(fonts, spread.font, Pace::Waited);
        expectSame(game, waited, spread.font, "shown when the other thread was done");
        Check(waited.fontsAhead == 0 || waited.fontsAhead == 2, "both fonts of a face are judged alike");
        const bool drawnAhead = waited.fontsAhead > 0;
        if (spread.expect == Expect::Ahead)
        {
            Check(drawnAhead, "a face without glyph programs is drawn ahead");
            Check(waited.takenFirst >= RestOfTextAhead && waited.takenSecond >= WholeTextAhead, "the game thread finds the characters that were drawn ahead");
        }
        if (spread.expect == Expect::Left) Check(!drawnAhead && waited.fontsLeft >= 2, "a hinted face is left to the game thread");
        if (drawnAhead)
        {
            if (number++ % 3 == 0) expectSame(game, ShowTwoFonts(fonts, spread.font, Pace::Meanwhile), spread.font, "shown while the other thread drew");
            facesAhead++;
        }
        else
        {
            Check(waited.ahead == 0 && waited.takenFirst + waited.takenSecond == 0, "the other thread draws nothing of a hinted face");
            expectSame(game, ShowTwoFonts(fonts, spread.font, Pace::Game), spread.font, "the game again");
            facesLeft++;
        }
        taken += waited.takenFirst + waited.takenSecond;
        ahead += waited.ahead;
    }
    std::printf("  drawn ahead: %d definitions in two sizes with %zu characters each, %d more left to the game thread; %llu characters drawn ahead, %llu of them shown\n",
                facesAhead, characters, facesLeft, ahead, taken);
}

// ---- Drawn ahead: a hinted face stays as it is ----------------------------------------------------------------------------

HDC ContextOf(int font)
{
    const auto object = static_cast<const char*>(Surface<void*(void*, int, wchar_t)>(0x97990)(FontManager(), font, L'A'));
    HDC context;
    memcpy(&context, object + fontcache::FontContext, sizeof context);
    return context;
}

// What Windows draws for a character of a font of the game's at this moment.
std::vector<std::byte> DrawnAtThisMoment(int font, wchar_t character)
{
    static constexpr MAT2 unchanged = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
    const HDC context = ContextOf(font);
    GLYPHMETRICS glyph;
    const DWORD size = GetGlyphOutlineW(context, character, GGO_GRAY8_BITMAP, &glyph, 0, nullptr, &unchanged);
    std::vector<std::byte> pixels(size == GDI_ERROR ? 0 : size);
    GetGlyphOutlineW(context, character, GGO_GRAY8_BITMAP, &glyph, static_cast<DWORD>(pixels.size()), pixels.data(), &unchanged);
    return pixels;
}

constexpr wchar_t Yen = 0xA5;

// The '8' of Verdana at 57 high, asked of Windows after each thing a game does with fonts of the face: the first '8', the yen
// sign, a second font object of the same font, the same once more when Windows has forgotten the font as 987E0 measures it, and
// another size. With us the face is judged at the first '8', and the later fonts find it judged.
std::vector<std::vector<std::byte>> EightsOfVerdana(const std::vector<int>& fonts, bool ahead)
{
    constexpr FontDefinition Verdana = { "Verdana", 57, 400, 0, 0, Antialias, true }, Striped = { "Verdana", 57, 400, 0, 2, Antialias, true };
    constexpr FontDefinition Blurred = { "Verdana", 57, 400, 2, 0, Antialias, true }, Smaller = { "Verdana", 31, 400, 0, 0, Antialias, true };
    Reset();
    ForgetFonts();
    if (ahead) Install(true);
    std::vector<std::vector<std::byte>> eights;
    Trace trace;
    const auto eight = [&] { eights.push_back(DrawnAtThisMoment(fonts[0], L'8')); };
    CreateFontLikeLua(fonts[0], Verdana);
    Show(trace, fonts[0], L'8');
    eight();
    Show(trace, fonts[0], Yen);
    eight();
    CreateFontLikeLua(fonts[1], Striped);
    eight();
    Show(trace, fonts[1], L'8');
    eight();
    ForgetFonts();
    CreateFontLikeLua(fonts[2], Blurred);
    eight();
    Show(trace, fonts[2], L'8');
    eight();
    CreateFontLikeLua(fonts[3], Smaller);
    eight();
    Show(trace, fonts[3], L'8');
    eight();
    if (ahead) Remove();
    return eights;
}

void TestHintedFace(const std::vector<int>& fonts)
{
    if (!HasFace("Verdana")) return;
    const auto game = EightsOfVerdana(fonts, false);
    Check(game == EightsOfVerdana(fonts, false), "Verdana's '8' comes the same in two runs of the game");
    const uint64_t leftBefore = fontcache::g_report.fontsLeft, aheadBefore = fontcache::g_report.fontsAhead;
    Check(game == EightsOfVerdana(fonts, true), "Windows draws a hinted face as in the game while fonts are drawn ahead");
    Check(fontcache::g_report.fontsLeft - leftBefore == 4 && fontcache::g_report.fontsAhead == aheadBefore, "every font of Verdana is left to the game thread");
    std::printf("  Verdana at 57 high: Windows draws %s '8' once the yen sign was drawn\n", game[0] != game[1] ? "another" : "the same");
}

// ---- Drawn ahead: what goes ---------------------------------------------------------------------------------------------

constexpr FontDefinition Herald = { "Roboto Th", 12, 400, 0, 0, Antialias, true };

// A font that the game deletes takes its pictures and its place with the other thread along, also while it is being drawn: the
// next font can get its context's number. Here that font asks Windows for the same font and so for pictures of the same sizes, but
// its own pixels differ by the scan lines.
Trace DeleteAndMakeAnother(const std::vector<int>& fonts, bool ahead, bool waited, bool& sameNumber)
{
    constexpr FontDefinition Smooth = { "Roboto Th", 30, 400, 0, 0, Antialias, true }, Striped = { "Roboto Th", 30, 400, 0, 2, Antialias, true };
    Reset();
    ForgetFonts();
    AddFontFile(ThinFile);
    if (ahead) Install(true);
    Trace trace;
    CreateFontLikeLua(fonts[0], Herald);
    Show(trace, fonts[0], L'A');
    CreateFontLikeLua(fonts[1], Smooth);
    if (ahead && waited) WaitForAhead();
    const HDC deleted = ContextOf(fonts[1]);
    DeleteGlyphs();
    DeleteFonts();
    CreateFontLikeLua(fonts[1], Striped);
    sameNumber = ContextOf(fonts[1]) == deleted;
    if (ahead) WaitForAhead();
    ShowText(trace, fonts[1], 0, ShownCharacters().size());
    if (ahead) Remove();
    return trace;
}

struct AfterFile
{
    Trace trace;
    uint64_t takenOfEarlier = 0, takenOfLater = 0;
};

// A font file that the game adds can change the file Windows draws a font from; here the italic file of a face that Windows
// slanted itself until then, or a file of another face. What was drawn ahead before goes, and a font made before is not drawn
// ahead any more. A font made after it is judged again and drawn ahead.
AfterFile FontFileComes(const std::vector<int>& fonts, size_t file, bool ahead, bool waited)
{
    constexpr FontDefinition SlantedHerald = { "Roboto Th", 12, 400, 0, 0, Antialias | Italic, true }, Earlier = { "Roboto Th", 30, 400, 0, 0, Antialias | Italic, true };
    constexpr FontDefinition Later = { "Roboto Th", 41, 400, 0, 0, Antialias | Italic, true };
    const size_t characters = ShownCharacters().size(), part = characters / FirstPart;
    Reset();
    ForgetFonts();
    AddFontFile(ThinFile);
    if (ahead) Install(true);
    AfterFile after;
    CreateFontLikeLua(fonts[0], SlantedHerald);
    Show(after.trace, fonts[0], L'A');
    CreateFontLikeLua(fonts[1], Earlier);
    if (ahead && waited) WaitForAhead();
    after.trace.Add(AddFontFile(file));
    EmptyCache();
    if (ahead) WaitForAhead();
    const uint64_t beforeEarlier = TakenFromAhead();
    ShowText(after.trace, fonts[1], 0, characters);
    after.takenOfEarlier = TakenFromAhead() - beforeEarlier;

    CreateFontLikeLua(fonts[2], Later);
    ShowText(after.trace, fonts[2], 0, part);
    if (ahead) WaitForAhead();
    const uint64_t beforeLater = TakenFromAhead();
    ShowText(after.trace, fonts[2], part, characters);
    after.takenOfLater = TakenFromAhead() - beforeLater;
    if (ahead) Remove();
    return after;
}

void TestFontsGone(const std::vector<int>& fonts)
{
    bool sameNumber = false, sameNumberWhileDrawn = false, unused = false;
    const Trace game = DeleteAndMakeAnother(fonts, false, false, unused);
    Check(game.FirstDifference(DeleteAndMakeAnother(fonts, true, true, sameNumber)) == SIZE_MAX, "a deleted font's pictures are not the next font's");
    Check(game.FirstDifference(DeleteAndMakeAnother(fonts, true, false, sameNumberWhileDrawn)) == SIZE_MAX, "a font deleted while it waits or is drawn is given up");
    std::printf("  a font deleted and another made: Windows gave the context's number again: %s, %s\n", sameNumber ? "yes" : "no", sameNumberWhileDrawn ? "yes" : "no");

    for (const size_t file : { CoolveticaFile, ThinItalicFile })
    {
        const AfterFile gameAfter = FontFileComes(fonts, file, false, false);
        for (const bool waited : { true, false })
        {
            const AfterFile ours = FontFileComes(fonts, file, true, waited);
            Check(gameAfter.trace.FirstDifference(ours.trace) == SIZE_MAX, "text looks as in the game after a font file came");
            Check(ours.takenOfEarlier == 0, "nothing of a font made before a font file came is drawn ahead");
            Check(ours.takenOfLater >= RestOfTextAhead, "a font made after a font file came is drawn ahead");
        }
    }
}

// More fonts than the other thread may keep pictures of: the bound holds, the fonts drawn longest ago went, and every font shows
// the game's text.
struct ManyFonts
{
    Trace trace;
    size_t mostBytes = 0;
    uint64_t takenOfNewest = 0, takenOfOldest = 0;
};

constexpr int LargeFonts = 14, LargeTall = 180;   // the ASCII pictures of one are 4 to 4.5 MB

ManyFonts ShowManyLargeFonts(const std::vector<int>& fonts, bool ahead)
{
    const size_t characters = ShownCharacters().size();
    Reset();
    ForgetFonts();
    AddFontFile(ThinFile);
    if (ahead) Install(true);
    ManyFonts many;
    CreateFontLikeLua(fonts[0], Herald);
    Show(many.trace, fonts[0], L'A');
    for (int i = 1; i <= LargeFonts; i++) CreateFontLikeLua(fonts[i], { "Roboto Th", LargeTall + i, 400, 0, 0, Antialias, false });
    const auto measure = [&many] { many.mostBytes = std::max(many.mostBytes, fontcache::g_report.aheadBytes.load()); };
    if (ahead)
    {
        WaitForAhead(measure);
        measure();
    }
    const uint64_t beforeNewest = TakenFromAhead();
    ShowText(many.trace, fonts[LargeFonts], 0, characters);
    const uint64_t beforeOldest = TakenFromAhead();
    ShowText(many.trace, fonts[1], 0, characters);
    many.takenOfNewest = beforeOldest - beforeNewest;
    many.takenOfOldest = TakenFromAhead() - beforeOldest;
    if (ahead) Remove();
    return many;
}

void TestAheadBound(const std::vector<int>& fonts)
{
    const ManyFonts game = ShowManyLargeFonts(fonts, false), ours = ShowManyLargeFonts(fonts, true);
    Check(game.trace.FirstDifference(ours.trace) == SIZE_MAX, "large fonts show the game's text");
    Check(ours.mostBytes <= fontcache::DrawAhead::MaxBytes && ours.mostBytes > fontcache::DrawAhead::MaxBytes / 2, "the pictures drawn ahead are bounded");
    Check(ours.takenOfNewest >= AsciiAhead && ours.takenOfOldest == 0, "the font drawn last is there, the one drawn first went");
    std::printf("  %d fonts of %d high drawn ahead: %.1f MB at most\n", LargeFonts, LargeTall, static_cast<double>(ours.mostBytes) / (1024.0 * 1024.0));
}

// What this is for: the frame that first shows text in a font that was made some frames before.
void MeasureFirstText(const std::vector<int>& fonts)
{
    const auto firstText = [&fonts](bool ahead)
    {
        Reset();
        ForgetFonts();
        AddFontFile(ThinFile);
        if (ahead) Install(true);
        Trace trace;
        CreateFontLikeLua(fonts[0], Herald);
        Show(trace, fonts[0], L'A');
        CreateFontLikeLua(fonts[1], { "Roboto Th", 32, 400, 0, 0, Antialias, true });
        if (ahead) WaitForAhead();
        const double start = Milliseconds();
        for (wchar_t character = L'!'; character <= L'~'; character++) Show(trace, fonts[1], character);
        const double took = Milliseconds() - start;
        if (ahead) Remove();
        return took;
    };
    const double gameText = firstText(false), ourText = firstText(true);
    std::printf("  first text in a font made before, 94 characters: %.1f -> %.1f ms\n", gameText, ourText);
}

bool LoadGame()
{
    SetDllDirectoryA((Game + "bin\\win64").c_str());
    g_surface = reinterpret_cast<unsigned char*>(LoadLibraryA((Game + "bin\\win64\\vguimatsurface.dll").c_str()));
    g_vgui = reinterpret_cast<unsigned char*>(LoadLibraryA((Game + "bin\\win64\\vgui2.dll").c_str()));
    SetDllDirectoryA(nullptr);
    if (!g_surface || !g_vgui) return false;

    std::fill(std::begin(g_dictionaryTable), std::end(g_dictionaryTable), reinterpret_cast<void*>(&Unexpected));
    g_dictionaryTable[0] = reinterpret_cast<void*>(&CreateTextureId);
    g_dictionaryTable[1] = reinterpret_cast<void*>(&DestroyTextureId);
    g_dictionaryTable[0x60 / 8] = reinterpret_cast<void*>(&SetPartOfTexture);
    g_dictionaryTable[0x70 / 8] = reinterpret_cast<void*>(&SetWholeTexture);
    std::fill(std::begin(g_fileSystemTable), std::end(g_fileSystemTable), reinterpret_cast<void*>(&Unexpected));
    g_fileSystemTable[0x100 / 8] = reinterpret_cast<void*>(&FullPath);
    g_fileSystemTable[0x1E8 / 8] = reinterpret_cast<void*>(&GetLocalCopy);
    g_fileSystemTable[0x3D8 / 8] = reinterpret_cast<void*>(&TrueCaseName);
    *reinterpret_cast<void***>(g_surface + RvaDictionary) = g_dictionaryTable;
    *reinterpret_cast<void****>(g_surface + RvaFileSystem) = &g_fileSystem;
    *reinterpret_cast<int*>(g_surface + RvaSurface + SurfaceBoundTexture) = -1;

    g_lookupStubs = enginepatch::AllocateNear(g_surface, 64);
    const auto silent = static_cast<void (*)(const char*, ...)>([](const char*, ...) {});
    for (const size_t import : { 0xD63F8, 0xD63E8 }) enginepatch::WriteCode(g_surface + import, &silent, sizeof silent);   // Msg, Warning
    return g_lookupStubs != nullptr;
}
}

int main()
{
    const bool loaded = LoadGame();
    Check(loaded, "the game's DLLs load");
    if (loaded)
    {
        std::vector<int> fonts(ScriptFonts);
        for (int& font : fonts) font = CreateFontNumber();
        TestScripts(fonts);
        TestCases(fonts);
        TestAddedFile(fonts);
        TestReusedContexts();
        TestBounds();
        TestGlyphPrograms();
        TestFaces();
        TestDrawnAhead(fonts);
        TestHintedFace(fonts);
        TestFontsGone(fonts);
        TestAheadBound(fonts);
        MeasureCreateFont(fonts);
        MeasureFirstText(fonts);
        Reset();
    }
    std::printf(g_failures ? "font cache: FAILED (%d)\n" : "font cache: PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
