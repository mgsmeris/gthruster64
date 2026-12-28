// Offline test of fontcache.h against the installed vguimatsurface.dll and vgui2.dll.
//
// The game's own font manager, fonts and glyph cache run with real Windows fonts; only the texture dictionary (its pages are kept
// here as pixels) and the file system are stand-ins. A long random script defines fonts, defines them again the same or another way,
// redefines them as the scheme loader does, adds font files, measures and draws. It runs on the game's code first, then with the
// patch, then with the patch and glyphlookup.h. Every width, return value, texture number and coordinate, every upload in its order
// and the pixels of every drawn character have to be the same.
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
    Game + "garrysmod\\resource\\fonts\\no such file.ttf",
};

bool AddFontFile(size_t number)
{
    fontcache::AddFontFileFn add;
    memcpy(&add, g_surface + fontcache::RvaSurfaceAddFileSlot, sizeof add);
    return add(SurfaceObject(), nullptr, AddedFiles[number].c_str());
}

// The state of a new game: no glyphs, no fonts, no added files. The font numbers stay, as in the module.
void Reset()
{
    Surface<void(char*)>(0xDA70)(Cache());
    Surface<void(void*)>(0x97280)(FontManager());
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

// ---- The random script ------------------------------------------------------------------------------------------------

enum Flags { Italic = 1, Underline = 2, Strikeout = 4, Symbol = 8, Antialias = 0x10, Rotary = 0x40, DropShadow = 0x80, Additive = 0x100, Outline = 0x200 };

FontDefinition RandomDefinition(std::mt19937& random)
{
    static const char* const faces[] = { "Arial", "Tahoma", "Verdana", "Roboto", "Roboto", "Coolvetica", "Marlett", "Webdings", "MS Gothic", "Courier New", "Segoe UI Symbol", "no such face", "" };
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

Trace RunScript(const std::vector<int>& fonts, unsigned seed)
{
    Reset();
    std::mt19937 random(seed);
    std::vector<FontDefinition> last(fonts.size(), FontDefinition{ "Arial", 20, 400, 0, 0, Antialias, false });
    Trace trace;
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
        trace.EndStep();
    }
    return trace;
}

// ---- The patch --------------------------------------------------------------------------------------------------------

unsigned char* g_lookupStubs;

void Install()
{
    Check(!fontcache::CheckSite(g_surface, g_vgui) && !fontcache::Hook(g_surface, g_vgui), "the patch goes in");
}
void Remove()
{
    Check(fontcache::CheckSite(g_surface, g_vgui) != nullptr, "a patched module is not patched again");
    Check(!fontcache::Unhook() && !fontcache::CheckSite(g_surface, g_vgui), "removal restores both modules");
}

uint64_t DrawnByWindows() { return fontcache::g_report.drawn; }

void TestScripts(const std::vector<int>& fonts)
{
    const auto expectSame = [&fonts](const Trace& game, unsigned seed, const char* with)
    {
        const size_t difference = game.FirstDifference(RunScript(fonts, seed));
        Check(difference == SIZE_MAX, "a script sees what the game gives");
        if (difference != SIZE_MAX) std::printf("    %s, script %u: step %zu of %zu\n", with, seed, difference, game.Steps());
    };
    int uploads = 0;
    uint64_t drawn = 0;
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
        Check(!glyphlookup::Unhook(g_surface), "the glyph lookups are restored");
    }
    Check(drawn < static_cast<uint64_t>(uploads), "fewer characters are drawn by Windows");
    std::printf("  scripts: %d of %d steps each, characters drawn by Windows %d -> %llu\n", Scripts, ScriptSteps, uploads, drawn);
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
    AddFontFile(0);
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
        AddFontFile(1);
        EmptyCache();
        for (const wchar_t character : { L'a', L'R', L'8' }) DrawCharacter(trace, fonts[0], character);
        trace.EndStep();
        return trace;
    };
    const auto withRegularFace = [&] { Reset(); AddFontFile(0); return drawBeforeAndAfter(); };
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
        MeasureCreateFont(fonts);
        Reset();
    }
    std::printf(g_failures ? "font cache: FAILED (%d)\n" : "font cache: PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
