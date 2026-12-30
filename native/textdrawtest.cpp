// Offline test of textdraw.h against the installed vguimatsurface.dll.
//
// The game's own font manager, fonts, glyph cache, DrawPrintText, DrawQuadArray and GetTextSize run with real Windows fonts. The
// texture dictionary (its pages are kept here as pixels), the material system, its render context and the mesh are stand-ins that
// record every draw with its vertices. Random strings are drawn and measured by the shipped functions and by the rewrites from
// the same state. Compared: the picture, painted draw by draw with 8-bit blending; all quads with their vertices; the material and
// mesh that stay bound; the text position; which glyphs are uploaded, in order; the sizes.
#include <windows.h>

#include "glyphlookup.h"
#include "textdraw.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <tuple>
#include <vector>

namespace
{
using enginepatch::At;

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    if (g_failures++ < 20) std::printf("  FAIL: %s\n", what);
}

double Milliseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
}

// ---- The texture dictionary -------------------------------------------------------------------------------------------

constexpr int PageSide = 256;
std::map<int, std::vector<uint32_t>> g_pages;
int g_nextTexture;
std::vector<uint64_t> g_uploads;
int g_withoutMaterial = -1;     // the texture that has no material: the surface's white one is taken

int CreateTextureId(void*, bool) { return g_nextTexture++; }
void DestroyTextureId(void*, int id) { g_pages.erase(id); }
void SetWholeTexture(void*, int id, const uint32_t* pixels, int wide, int tall, int, int, bool) { g_pages[id].assign(pixels, pixels + wide * tall); }
void SetPartOfTexture(void*, int id, int x, int y, const uint32_t* pixels, int wide, int tall)
{
    g_uploads.push_back(static_cast<uint64_t>(id) << 32 | static_cast<uint32_t>(y * PageSide + x));
    std::vector<uint32_t>& page = g_pages[id];
    page.resize(PageSide * PageSide);
    for (int row = 0; row < tall; row++) std::copy_n(pixels + row * wide, wide, page.begin() + (y + row) * PageSide + x);
}
void* MaterialOf(void*, int id) { return id == g_withoutMaterial ? nullptr : reinterpret_cast<void*>(static_cast<intptr_t>(id) + 1); }
void BindMaterial(void*, int, void*) {}
void Unexpected() { Check(false, "a function of a stand-in that text drawing does not use"); }

// ---- The material system ----------------------------------------------------------------------------------------------

struct Vertex
{
    float x, y, z;
    uint32_t color;
    float u, v;
    auto operator<=>(const Vertex&) const = default;
};
struct Draw
{
    const void* material;
    std::vector<Vertex> vertices;
};
std::vector<Draw> g_draws;
bool g_record = true;           // off while timing
int g_references;

struct Mesh
{
    void** table;
    void* indexTable;
    const void* material;
    int vertices;
};
Vertex g_vertices[textdraw::MaxQuads * 8 * 4];
unsigned short g_indices[textdraw::MaxQuads * 8 * 6];
void* g_meshTable[32];
void* g_contextTable[96];
void* g_systemTable[128];
Mesh g_mesh = { g_meshTable, nullptr, nullptr, 0 };
void** g_context = g_contextTable;
void** g_system = g_systemTable;

// A new page's texture and material: whatever is called on them does nothing; the texture's name is asked for.
void* g_resourceTable[64];
void** g_resource = g_resourceTable;
const char* NameOrNothing(void*) { return "page"; }
void* MakeResource() { return &g_resource; }

void SetPrimitive(Mesh*, int type) { Check(type == 2, "triangles"); }
void Lock(Mesh*, int vertices, int indices, char* description)
{
    Check(vertices * 6 == indices * 4 && vertices <= static_cast<int>(std::size(g_vertices)), "the size of a mesh");
    memset(description, 0, 0x100);
    At<int>(description, 0x00) = At<int>(description, 0x10) = At<int>(description, 0x18) = At<int>(description, 0x48) = sizeof(Vertex);
    At<void*>(description, 0x58) = &g_vertices[0].x;
    At<void*>(description, 0x78) = &g_vertices[0].color;
    At<void*>(description, 0x88) = &g_vertices[0].u;
    At<void*>(description, 0xF0) = g_indices;
    At<unsigned char>(description, 0x100) = 1;
}
void Unlock(Mesh* mesh, int vertices, int, void*) { mesh->vertices = vertices; }
void DrawMesh(Mesh* mesh, int first, int count)
{
    Check(first == -1 && count == 0, "a whole mesh is drawn");
    if (g_record) g_draws.push_back({ mesh->material, { g_vertices, g_vertices + mesh->vertices } });
}
void AddReference(void*) { g_references++; }
void Release(void*) { g_references--; }
void* GetContext(void*) { return &g_context; }
void* GetDynamicMesh(void*, bool buffered, void* vertices, void* indices, void* material)
{
    Check(buffered && !vertices && !indices, "a buffered dynamic mesh");
    g_mesh.material = material;
    return &g_mesh;
}

// ---- The module -------------------------------------------------------------------------------------------------------

constexpr size_t RvaSurface = 0x122BB0, RvaDictionary = 0x11C048;
constexpr size_t RvaClip = 0x121680, SurfaceBoundTexture = 0x3D8, SurfaceDepth = 0x104B0;
struct Clip { uint32_t keepCoordinates, unused; int left, top, right, bottom; unsigned char on; };    // the globals ClipRect (AED0) reads

unsigned char* g_dll;
void* g_dictionaryTable[32];
unsigned char* g_stubs;

template <class Function>
Function* InDll(size_t rva) { return reinterpret_cast<Function*>(g_dll + rva); }
char* Surface() { return reinterpret_cast<char*>(g_dll + RvaSurface); }
int CreateFontNumber() { return InDll<int(void*)>(0x11BC0)(Surface()); }
void DeleteGlyphs() { InDll<void(void*)>(0xDA70)(g_dll + textdraw::RvaGlyphCache); }

enum Flags { Italic = 1, Underline = 2, Strikeout = 4, Antialias = 0x10, DropShadow = 0x80, Additive = 0x100, Outline = 0x200 };
struct FontDefinition { const char* face; int tall, weight, blur, scanlines, flags; };
bool DefineFont(int font, const FontDefinition& d, int first = 0, int last = 0)
{
    return InDll<bool(void*, int, const char*, int, int, int, int, int, int, int)>(0x1BA60)(Surface(), font, d.face, d.tall, d.weight, d.blur, d.scanlines, d.flags, first, last);
}
using GetTextSizeOfSurface = void(void*, int, const wchar_t*, int*, int*);
void MeasureText(int font, const wchar_t* text, int& wide, int& tall) { enginepatch::Method<GetTextSizeOfSurface>(Surface(), 0x4D0)(Surface(), font, text, &wide, &tall); }
void DrawText(const std::wstring& text, int type) { enginepatch::Method<textdraw::DrawPrintTextFn>(Surface(), 0xB0)(Surface(), text.c_str(), static_cast<int>(text.size()), type); }

bool LoadGame()
{
    const std::string bin = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    SetDllDirectoryA(bin.c_str());
    g_dll = reinterpret_cast<unsigned char*>(LoadLibraryA((bin + "\\vguimatsurface.dll").c_str()));
    SetDllDirectoryA(nullptr);
    if (!g_dll) return false;
    const auto fill = [](auto& table) { std::fill(std::begin(table), std::end(table), reinterpret_cast<void*>(&Unexpected)); };
    fill(g_dictionaryTable); fill(g_meshTable); fill(g_contextTable); fill(g_systemTable);
    g_dictionaryTable[0] = reinterpret_cast<void*>(&CreateTextureId);
    g_dictionaryTable[1] = reinterpret_cast<void*>(&DestroyTextureId);
    g_dictionaryTable[textdraw::SlotGetTextureMaterial / 8] = reinterpret_cast<void*>(&MaterialOf);
    g_dictionaryTable[0x60 / 8] = reinterpret_cast<void*>(&SetPartOfTexture);
    g_dictionaryTable[0x70 / 8] = reinterpret_cast<void*>(&SetWholeTexture);
    g_meshTable[0x58 / 8] = reinterpret_cast<void*>(&SetPrimitive);
    g_meshTable[0x68 / 8] = reinterpret_cast<void*>(&DrawMesh);
    g_meshTable[0x90 / 8] = reinterpret_cast<void*>(&Lock);
    g_meshTable[0xA8 / 8] = reinterpret_cast<void*>(&Unlock);
    g_contextTable[textdraw::SlotAddRef / 8] = reinterpret_cast<void*>(&AddReference);
    g_contextTable[textdraw::SlotRelease / 8] = reinterpret_cast<void*>(&Release);
    g_contextTable[textdraw::SlotGetDynamicMesh / 8] = reinterpret_cast<void*>(&GetDynamicMesh);
    g_systemTable[textdraw::SlotGetRenderContext / 8] = reinterpret_cast<void*>(&GetContext);
    std::fill(std::begin(g_resourceTable), std::end(g_resourceTable), reinterpret_cast<void*>(&NameOrNothing));
    g_dictionaryTable[0x28 / 8] = g_dictionaryTable[0x30 / 8] = reinterpret_cast<void*>(&BindMaterial);
    g_systemTable[0x230 / 8] = g_systemTable[0x288 / 8] = reinterpret_cast<void*>(&MakeResource);
    At<void*>(g_dll, RvaDictionary) = g_dictionaryTable;
    At<void*>(g_dll, textdraw::RvaMaterialSystem) = &g_system;
    At<int>(Surface(), SurfaceBoundTexture) = -1;
    At<float>(Surface(), SurfaceDepth) = 0.25f;
    At<void*>(Surface(), textdraw::SurfaceWhite) = reinterpret_cast<void*>(intptr_t(0x7777));
    const auto silent = static_cast<void (*)(const char*, ...)>([](const char*, ...) {});
    for (const size_t import : { 0xD63F8, 0xD63E8 }) enginepatch::WriteCode(g_dll + import, &silent, sizeof silent);   // Msg, Warning
    g_stubs = enginepatch::AllocateNear(g_dll, 64 + textdraw::StubBytes);
    return g_stubs != nullptr;
}

void Install()
{
    Check(!glyphlookup::CheckSite(g_dll) && !textdraw::CheckSite(g_dll), "both sites are the known build's");
    Check(glyphlookup::HookSite(g_dll, g_stubs) && textdraw::HookSite(g_dll, g_stubs + 64), "both patches go in");
    Check(textdraw::CheckSite(g_dll) != nullptr, "a patched module is not patched again");
}
void Remove()
{
    Check(!textdraw::Unhook() && !glyphlookup::Unhook(g_dll), "both patches go out");
    Check(!glyphlookup::CheckSite(g_dll) && !textdraw::CheckSite(g_dll), "removal restores the module");
}

// ---- The picture ------------------------------------------------------------------------------------------------------

constexpr int ScreenWide = 640, ScreenTall = 160;
using Screen = std::vector<std::array<uint8_t, 3>>;

// Every draw in its order. The quads stand on whole pixels, so a pixel's middle picks one texel. Blended in 8 bits, by the source's
// alpha, which gives another result when two quads change places.
Screen Paint(const std::vector<Draw>& draws)
{
    Screen screen(ScreenWide * ScreenTall, { 40, 90, 160 });
    for (const Draw& draw : draws)
        for (size_t q = 0; q + 4 <= draw.vertices.size(); q += 4)
        {
            const Vertex &a = draw.vertices[q], &c = draw.vertices[q + 2];
            // A page has two texture ids in a row, the second one for additive fonts, and its pixels are under the first.
            const int id = static_cast<int>(reinterpret_cast<intptr_t>(draw.material)) - 1;
            const auto page = g_pages.contains(id) ? g_pages.find(id) : g_pages.find(id - 1);
            for (int y = std::max(0, static_cast<int>(a.y)); y < std::min<int>(ScreenTall, static_cast<int>(c.y)); y++)
                for (int x = std::max(0, static_cast<int>(a.x)); x < std::min<int>(ScreenWide, static_cast<int>(c.x)); x++)
                {
                    const float s = a.u + (static_cast<float>(x) + 0.5f - a.x) / (c.x - a.x) * (c.u - a.u), t = a.v + (static_cast<float>(y) + 0.5f - a.y) / (c.y - a.y) * (c.v - a.v);
                    const int column = std::clamp(static_cast<int>(s * PageSide), 0, PageSide - 1), row = std::clamp(static_cast<int>(t * PageSide), 0, PageSide - 1);
                    const uint32_t texel = page == g_pages.end() ? 0x80FFFFFF : page->second[static_cast<size_t>(row * PageSide + column)];
                    const uint32_t alpha = (texel >> 24) * (a.color >> 24) / 255;
                    for (int channel = 0; channel < 3; channel++)
                    {
                        uint8_t& to = screen[static_cast<size_t>(y * ScreenWide + x)][static_cast<size_t>(channel)];
                        const uint32_t from = (texel >> 8 * channel & 255) * (a.color >> 8 * channel & 255) / 255;
                        to = static_cast<uint8_t>((from * alpha + to * (255 - alpha) + 127) / 255);
                    }
                }
        }
    return screen;
}

// The quads of all draws with their materials, regardless of the order.
using QuadList = std::vector<std::tuple<const void*, std::array<Vertex, 4>>>;
QuadList AllQuads(const std::vector<Draw>& draws)
{
    QuadList quads;
    for (const Draw& draw : draws)
        for (size_t q = 0; q + 4 <= draw.vertices.size(); q += 4)
            quads.push_back({ draw.material, { draw.vertices[q], draw.vertices[q + 1], draw.vertices[q + 2], draw.vertices[q + 3] } });
    std::sort(quads.begin(), quads.end());
    return quads;
}

// ---- Random strings ---------------------------------------------------------------------------------------------------

constexpr int Fonts = 14;
FontDefinition RandomDefinition(std::mt19937& random)
{
    static const char* const faces[] = { "Arial", "Tahoma", "Verdana", "Segoe UI", "Times New Roman", "Marlett", "MS Gothic", "Courier New", "no such face" };
    static const int flags[] = { Antialias, Antialias, Antialias, Antialias | Additive, Antialias | Outline, DropShadow, Italic | Antialias, Underline | Antialias, Strikeout, 0 };
    return { faces[random() % std::size(faces)], static_cast<int>(6 + random() % 60), random() % 2 ? 400 : 700, random() % 6 ? 0 : 3, random() % 8 ? 0 : 2, flags[random() % std::size(flags)] };
}

std::wstring RandomText(std::mt19937& random)
{
    std::wstring text(random() % 30 == 0 ? 200 + random() % 120 : random() % 40, L' ');
    const bool plain = random() % 4 != 0;
    for (wchar_t& ch : text)
    {
        const auto kind = plain ? 0 : random() % 16;
        if (kind < 10) ch = static_cast<wchar_t>(32 + random() % 95);
        else if (kind == 10) ch = L'\n';
        else if (kind == 11) ch = L'\t';
        else if (kind == 12) ch = static_cast<wchar_t>(1 + random() % 31);
        else if (kind == 13) ch = static_cast<wchar_t>(0xA0 + random() % 0x60);
        else if (kind == 14) ch = static_cast<wchar_t>(0x2000 + random() % 0x40);     // spaces and marks above ASCII
        else ch = static_cast<wchar_t>(1 + random() % 0xFFFF);
    }
    return text;
}

struct Result
{
    std::vector<Draw> draws;
    std::vector<uint64_t> uploads;
    int textX, wide, tall;
    const void *mesh, *material;
};

struct Case
{
    std::wstring text;
    int font, type, x, y, originX, originY;
    uint32_t color;
    Clip clip;
};

Result Run(const Case& c, bool measureFirst)
{
    char* const surface = Surface();
    At<int>(surface, textdraw::SurfaceOriginX) = c.originX;
    At<int>(surface, textdraw::SurfaceOriginY) = c.originY;
    At<int>(surface, textdraw::SurfaceTextX) = c.x;
    At<int>(surface, textdraw::SurfaceTextY) = c.y;
    At<int>(surface, textdraw::SurfaceTextFont) = c.font;
    At<uint32_t>(surface, textdraw::SurfaceTextColor) = c.color;
    At<void*>(surface, textdraw::SurfaceMesh) = nullptr;
    At<Clip>(g_dll, RvaClip) = c.clip;
    g_draws.clear();
    g_uploads.clear();
    g_mesh.material = nullptr;
    Result result{};
    if (measureFirst) MeasureText(c.font, c.text.c_str(), result.wide, result.tall);
    DrawText(c.text, c.type);
    if (!measureFirst) MeasureText(c.font, c.text.c_str(), result.wide, result.tall);
    result.draws = g_draws;
    result.uploads = g_uploads;
    result.textX = At<int>(surface, textdraw::SurfaceTextX);
    result.mesh = At<void*>(surface, textdraw::SurfaceMesh);
    result.material = g_mesh.material;
    Check(g_references == 0, "every render context is given back");
    return result;
}

void Compare(const Result& game, const Result& ours)
{
    Check(game.textX == ours.textX, "the text position");
    Check(game.wide == ours.wide && game.tall == ours.tall, "the size");
    Check(game.mesh == ours.mesh && game.material == ours.material, "the mesh and material that stay bound");
    Check(AllQuads(game.draws) == AllQuads(ours.draws), "the quads");
    Check(ours.draws.size() <= game.draws.size(), "not more draws");
    if (game.draws.size() != ours.draws.size()) Check(Paint(game.draws) == Paint(ours.draws), "the picture");
}

void TestRandomStrings(const std::vector<int>& fonts)
{
    constexpr int Rounds = 25, StringsPerRound = 400;
    size_t gameDraws = 0, ourDraws = 0, regrouped = 0;
    textdraw::g_report = {};
    for (int round = 0; round < Rounds; round++)
    {
        std::mt19937 random(static_cast<unsigned>(round) + 1);
        DeleteGlyphs();
        for (const int font : fonts)
            if (random() % 3 == 0) DefineFont(font, RandomDefinition(random), 32, 0x3FF);   // an amalgam that lacks characters
            else DefineFont(font, RandomDefinition(random));
        for (int i = 0; i < StringsPerRound; i++)
        {
            Case c;
            c.text = RandomText(random);
            c.font = random() % 100 ? fonts[random() % fonts.size()] : static_cast<int>(random() % 2) * 100000;
            c.type = static_cast<int>(random() % 3);
            c.x = static_cast<int>(random() % 300) - 40;
            c.y = static_cast<int>(random() % 120) - 20;
            c.originX = static_cast<int>(random() % 60) - 10;
            c.originY = static_cast<int>(random() % 20);
            c.color = random();
            c.clip = { 0, 0, static_cast<int>(random() % 200), static_cast<int>(random() % 60), static_cast<int>(200 + random() % 440), static_cast<int>(60 + random() % 100), static_cast<unsigned char>(random() % 2) };
            // A material may be missing for a page.
            g_withoutMaterial = random() % 20 ? -1 : static_cast<int>(random() % static_cast<unsigned>(std::max(1, g_nextTexture)));
            const bool measureFirst = random() % 2;
            Run(c, measureFirst);                                           // the caches fill the same for both
            const Result game = Run(c, measureFirst);
            Install();
            const Result ours = Run(c, measureFirst);
            Remove();
            Compare(game, ours);
            gameDraws += game.draws.size();
            ourDraws += ours.draws.size();
            regrouped += game.draws.size() != ours.draws.size();
        }
    }
    g_withoutMaterial = -1;
    Check(regrouped > 500 && textdraw::g_report.strings > 5000, "enough strings are drawn by the rewrite, and in fewer draws");
    std::printf("  random strings: %d, %llu drawn by the rewrite, %zu with fewer draws; draws %zu -> %zu\n", Rounds * StringsPerRound,
                static_cast<unsigned long long>(textdraw::g_report.strings), regrouped, gameDraws, ourDraws);
}

// Text whose characters nobody has shown before: the same uploads to the same places, and the same drawing, from empty caches.
void TestFirstShown(const std::vector<int>& fonts)
{
    const auto script = [&fonts](bool ours)
    {
        std::vector<Result> results;
        for (unsigned seed = 1; seed <= 12; seed++)
        {
            std::mt19937 random(seed * 77);
            DeleteGlyphs();
            g_pages.clear();
            g_nextTexture = 0;
            InDll<void(void*)>(0x97280)(g_dll + 0x11F530);       // every font object with its widths
            for (const int font : fonts) DefineFont(font, RandomDefinition(random));
            if (ours) Install();
            for (int i = 0; i < 120; i++)
            {
                const Case c = { RandomText(random), fonts[random() % fonts.size()], 0, 10, 10, 0, 0, 0xC0A08060, {} };
                results.push_back(Run(c, random() % 2 != 0));
                if (random() % 40 == 0) DeleteGlyphs();
            }
            if (ours) Remove();
        }
        return results;
    };
    const std::vector<Result> game = script(false), ours = script(true);
    size_t uploads = 0;
    for (size_t i = 0; i < game.size(); i++)
    {
        Check(game[i].uploads == ours[i].uploads, "the uploads");
        Check(game[i].textX == ours[i].textX && game[i].wide == ours[i].wide && game[i].tall == ours[i].tall, "position and size from empty caches");
        Check(AllQuads(game[i].draws) == AllQuads(ours[i].draws), "the quads from empty caches");
        uploads += game[i].uploads.size();
    }
    std::printf("  from empty caches: %zu strings, %zu glyphs uploaded\n", game.size(), uploads);
}

void TestOddCalls(const std::vector<int>& fonts)
{
    const auto run = [&]
    {
        std::vector<int> seen;
        At<int>(Surface(), textdraw::SurfaceTextFont) = fonts[0];
        At<int>(Surface(), textdraw::SurfaceTextX) = 5;
        const auto draw = enginepatch::Method<textdraw::DrawPrintTextFn>(Surface(), 0xB0);
        draw(Surface(), nullptr, 4, 0);
        draw(Surface(), L"abc", 0, 0);
        seen.push_back(At<int>(Surface(), textdraw::SurfaceTextX));
        for (const wchar_t* text : { static_cast<const wchar_t*>(nullptr), L"", L"\n\n", L" ", L"a\nbcd\n" })
            for (const int font : { fonts[0], 0, 100000 })
            {
                int wide = -7, tall = -7;
                MeasureText(font, text, wide, tall);
                seen.push_back(wide);
                seen.push_back(tall);
            }
        return seen;
    };
    const std::vector<int> game = run();
    Install();
    const std::vector<int> ours = run();
    Remove();
    Check(game == ours, "no text, no length, no font");
}

// A HUD: fonts as addons define them, characters shown in the order the strings bring them, as after surface.CreateFont.
void Measure(const std::vector<int>& fonts)
{
    static const FontDefinition hud[] = { { "Arial", 18, 400, 0, 0, Antialias }, { "Tahoma", 14, 400, 0, 0, Antialias }, { "Segoe UI", 22, 700, 0, 0, Antialias }, { "Verdana", 16, 700, 0, 0, Antialias },
                                          { "Tahoma", 28, 400, 0, 0, Antialias }, { "Arial", 20, 700, 0, 0, Antialias }, { "Segoe UI", 18, 400, 0, 0, Antialias }, { "Arial", 24, 400, 0, 0, Antialias } };
    static const wchar_t* const texts[] = { L"Health: 100", L"Citizen", L"$12,450", L"Wallet: $1,250 (+45)", L"Marcus Webb [CP]", L"Press E to open the door", L"Salary: $45 / 5 min", L"Ammo 30 / 120",
                                            L"This property is owned by Quentin Joyce", L"Zone: Downtown", L"FPS 61 Ping 38", L"Wanted by the police!", L"Laws of the Land", L"1. Do not attack other citizens except in self-defence." };
    DeleteGlyphs();
    for (size_t i = 0; i < std::size(hud); i++) DefineFont(fonts[i], hud[i]);
    At<Clip>(g_dll, RvaClip) = {};
    const auto each = [&](const auto& call)
    {
        for (size_t i = 0; i < std::size(hud); i++)
            for (const wchar_t* text : texts) call(fonts[i], text);
    };
    const auto draw = [](int font, const wchar_t* text)
    {
        At<int>(Surface(), textdraw::SurfaceTextFont) = font;
        At<int>(Surface(), textdraw::SurfaceTextX) = 10;
        enginepatch::Method<textdraw::DrawPrintTextFn>(Surface(), 0xB0)(Surface(), text, static_cast<int>(wcslen(text)), 0);
    };
    const auto size = [](int font, const wchar_t* text) { int wide, tall; MeasureText(font, text, wide, tall); };
    each(draw);
    each(size);
    constexpr int Rounds = 9, Repeats = 60;
    const auto nanoseconds = [&](const auto& call)
    {
        const double start = Milliseconds();
        for (int i = 0; i < Repeats; i++) each(call);
        return (Milliseconds() - start) * 1e6 / (Repeats * static_cast<double>(std::size(hud) * std::size(texts)));
    };
    g_record = false;
    struct Times { double draw = 1e9, size = 1e9; } game, lookups, ours;
    const auto measure = [&](Times& best) { best.draw = std::min(best.draw, nanoseconds(draw)); best.size = std::min(best.size, nanoseconds(size)); };
    textdraw::g_report = {};
    for (int round = 0; round < Rounds; round++)
    {
        measure(game);
        Check(glyphlookup::HookSite(g_dll, g_stubs), "the glyph lookups go in");
        measure(lookups);
        Check(!glyphlookup::Unhook(g_dll), "the glyph lookups go out");
        Install();
        measure(ours);
        Remove();
    }
    g_record = true;
    const textdraw::Report& report = textdraw::g_report;
    std::printf("  a HUD's strings, per call (material system and mesh do nothing): draw %.0f, with vgui_glyph_lookup %.0f, rewritten %.0f ns; size %.0f, %.0f, %.0f ns\n"
                "  draws per string %.2f -> %.2f\n", game.draw, lookups.draw, ours.draw, game.size, lookups.size, ours.size,
                static_cast<double>(report.shippedDraws) / static_cast<double>(report.strings), static_cast<double>(report.draws) / static_cast<double>(report.strings));
}
}

int main()
{
    const bool loaded = LoadGame();
    Check(loaded, "vguimatsurface.dll loads");
    if (loaded)
    {
        std::vector<int> fonts(Fonts);
        for (int& font : fonts) font = CreateFontNumber();
        TestRandomStrings(fonts);
        TestFirstShown(fonts);
        TestOddCalls(fonts);
        Measure(fonts);
    }
    std::printf(g_failures ? "text drawing: FAILED (%d)\n" : "text drawing: PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
