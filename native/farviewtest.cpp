// Offline test of the unlimited view distance (gfx_unlimited_distance, farview.h, sr/lod.h): farviewtest.exe
//  1. the installed client.dll and engine.dll, read from disk and never loaded: the site checks accept the known build and
//     refuse a changed byte in each checked range; the writes go into a private copy and come out again; the new far plane
//     function, run from an executable page, returns FarZ; the rewritten branches land where the comments say;
//  2. the depth the D3D12 renderer writes with gfx_reversed_z for that far plane, computed as the vertex shader does (float,
//     the view and projection the renderer builds): 1 at the near plane, falling with distance, still inside the far plane at
//     the map's longest line, and surfaces one unit apart told apart at 50000 units;
//  3. the far LOD and the sub-pixel test of our studiorender against the switch points of a made-up model.
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "farview.h"
#include "fullbatches.h"
#include "sa12/dynamic.h"
#include "sr/lod.h"

static int g_fail;
static void Check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }

static const wchar_t* const ClientPath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\client.dll";
static const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";

// The file's sections laid out at their rvas in one writable block (never executed).
static unsigned char* MapImage(const wchar_t* path)
{
    std::ifstream f(path, std::ios::binary);
    std::vector<unsigned char> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (file.size() < 0x1000) return nullptr;
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data())->e_lfanew);
    auto image = static_cast<unsigned char*>(VirtualAlloc(nullptr, nt->OptionalHeader.SizeOfImage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!image) return nullptr;
    memcpy(image, file.data(), nt->OptionalHeader.SizeOfHeaders);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++)
        memcpy(image + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData, min(sec[i].SizeOfRawData, sec[i].Misc.VirtualSize));
    return image;
}

// ---- 1. the sites ---------------------------------------------------------------------------

static size_t BranchTarget(const unsigned char* image, size_t at, size_t opcodeBytes)
{
    int rel;
    memcpy(&rel, image + at + opcodeBytes, 4);
    return at + opcodeBytes + 4 + rel;
}

static void TestSites()
{
    printf("client.dll and engine.dll sites\n");
    unsigned char* cl = MapImage(ClientPath);
    unsigned char* en = MapImage(EnginePath);
    Check(cl && en, "client.dll and engine.dll read from disk");
    if (!cl || !en) return;
    Check(!farview::CheckClient(cl), "the known client.dll is accepted");
    Check(!farview::CheckEngine(en), "the known engine.dll gives full opacity for a negative factor");

    for (size_t at : { size_t(0x2F3540), size_t(0x2F3540 + 0xED), size_t(0x307CBE), size_t(0x307D1A), size_t(0x307D35), size_t(0x209D20),
                       size_t(0x209D5B), size_t(0x209DD9), farview::RvaFadeOpaque })
    {
        cl[at] ^= 0x10;
        Check(farview::CheckClient(cl) != nullptr, "a changed byte of client.dll is refused");
        cl[at] ^= 0x10;
    }
    for (size_t at : { size_t(0x221C90), size_t(0x221CA4), size_t(0x2219FF), size_t(0x221A08), farview::RvaPropOpaque })
    {
        en[at] ^= 0x10;
        Check(farview::CheckEngine(en) != nullptr, "a changed byte of engine.dll is refused");
        en[at] ^= 0x10;
    }

    // What the original branches do, read from the file: the static prop branch skips exactly the load of -1, the entity fade
    // branch goes to the return of 255, and the engine's negative factor branch goes to the full opacity store.
    Check(cl[0x307D1A] == 0x76 && cl[0x307D1B] == 0x08 && 0x307D1C + 8 == 0x307D24 && !memcmp(cl + 0x307D1C, "\xF3\x0F\x10\x35", 4),
          "the static prop branch skips only the load of the -1 factor");
    float minusOne;
    memcpy(&minusOne, cl + BranchTarget(cl, 0x307D1C, 4), 4);
    Check(minusOne == -1.0f, "and that load reads -1");
    Check(BranchTarget(cl, 0x209D5B, 2) == farview::RvaFadeOpaque, "the devshots branch of the entity fade goes to the return of 255");
    Check(BranchTarget(en, 0x221A08, 2) == farview::RvaPropOpaque, "the engine's negative factor branch goes to the full opacity store");

    std::vector<unsigned char> before(cl + 0x200000, cl + 0x310000);
    Check(farview::Apply(cl, farview::AllParts), "the writes go into a private copy");
    Check(farview::CheckClient(cl) != nullptr, "a written client.dll is not written again");
    Check(cl[0x307D1A] == 0x90 && cl[0x307D1B] == 0x90, "the static prop branch is gone");
    Check(cl[0x209D5B] == 0xE9 && BranchTarget(cl, 0x209D5B, 1) == farview::RvaFadeOpaque, "the entity fade always returns 255");

    uint64_t target = 0;
    memcpy(&target, cl + farview::ZFarFunction.rva + 2, 8);
    Check(cl[farview::ZFarFunction.rva] == 0x48 && cl[farview::ZFarFunction.rva + 1] == 0xB8 && target == reinterpret_cast<uint64_t>(&farview::ZFarHook),
          "GetZFar jumps to the hook");
    // The hook with a stand-in for the stock function: the larger of the map's far plane and the distance chosen.
    const farview::ZFarFn trampoline = farview::g_stockZFar;
    farview::g_stockZFar = [](void*) { return 20000.0f; };
    farview::g_farZ = 0.0f;
    Check(farview::ZFarHook(nullptr) == 20000.0f, "at the map's default the map's far plane stays");
    farview::g_farZ = 12000.0f;
    Check(farview::ZFarHook(nullptr) == 20000.0f, "a distance below the map's far plane does not shorten it");
    farview::g_farZ = farview::FarZ;
    Check(farview::ZFarHook(nullptr) == farview::FarZ, "a distance beyond it moves the far plane out");
    farview::g_stockZFar = trampoline;
    farview::Remove(cl, farview::AllParts);
    Check(!farview::CheckClient(cl) && !memcmp(before.data(), cl + 0x200000, before.size()), "Remove puts every byte back");

    Check(farview::Apply(cl, farview::FarPlane | farview::EntityFade) && cl[0x307D1A] == 0x76, "the static prop part can be left out");
    farview::Remove(cl, farview::AllParts);
    Check(!farview::CheckClient(cl), "and Remove of all parts then restores the two written");
    VirtualFree(cl, 0, MEM_RELEASE);
    VirtualFree(en, 0, MEM_RELEASE);
}

// The three batch loops of fullbatches.h: accepted, refused after any change, written and restored in a private copy.
static void TestFullBatches()
{
    printf("engine.dll batch loops\n");
    unsigned char* en = MapImage(EnginePath);
    Check(en && !fullbatches::Check(en), "the known engine.dll is accepted");
    if (!en) return;
    for (const fullbatches::Site& site : fullbatches::Sites)
    {
        for (size_t at : { site.loop.rva, site.jump + 2, site.loop.rva + site.loop.size - 1 })
        {
            en[at] ^= 0x10;
            Check(fullbatches::Check(en) != nullptr, "a changed byte of a loop is refused");
            en[at] ^= 0x10;
        }
        Check(BranchTarget(en, site.jump, 2) == site.dropsAt, "a full list goes to the warning");
        Check(site.drawsAt >= site.loop.rva && site.drawsAt < site.loop.rva + site.loop.size, "the way that draws it lies in the checked code");
    }
    const std::vector<unsigned char> before(en + 0xFA000, en + 0x143000);
    Check(fullbatches::Apply(en) && fullbatches::Check(en) != nullptr, "the jumps are written once");
    for (const fullbatches::Site& site : fullbatches::Sites) Check(BranchTarget(en, site.jump, 2) == site.drawsAt, "a full list is drawn");
    fullbatches::Remove(en);
    Check(!memcmp(before.data(), en + 0xFA000, before.size()), "Remove puts every byte back");
    VirtualFree(en, 0, MEM_RELEASE);
}

// ---- 2. the reversed depth at the new far plane ---------------------------------------------

struct Eye
{
    float position[3], forward[3], right[3], up[3];
};

// The view matrix the engine loads (D3DX row vectors, right handed: the camera looks down -z).
static sa12::M4 ViewMatrix(const Eye& e)
{
    sa12::M4 v = sa12::M4::Identity();
    const float back[3] = { -e.forward[0], -e.forward[1], -e.forward[2] };
    for (int i = 0; i < 3; i++) { v.m[i][0] = e.right[i]; v.m[i][1] = e.up[i]; v.m[i][2] = back[i]; }
    for (int j = 0; j < 3; j++)
    {
        const float* axis = j == 0 ? e.right : j == 1 ? e.up : back;
        v.m[3][j] = -(axis[0] * e.position[0] + axis[1] * e.position[1] + axis[2] * e.position[2]);
    }
    return v;
}

// Clip z and w of a world point, in float, as the vertex shader computes them from the view-projection constants.
static void Clip(const sa12::M4& viewProj, const float point[3], float* z, float* w)
{
    *z = point[0] * viewProj.m[0][2] + point[1] * viewProj.m[1][2] + point[2] * viewProj.m[2][2] + viewProj.m[3][2];
    *w = point[0] * viewProj.m[0][3] + point[1] * viewProj.m[1][3] + point[2] * viewProj.m[2][3] + viewProj.m[3][3];
}

static void TestReversedDepth()
{
    printf("reversed float depth with the far plane at %.2f\n", farview::FarZ);
    constexpr float NearZ = 3.0f;   // CViewRender::GetZNear (client 2F3530)
    sa12::Transforms t;
    t.SetMode(sa12::Transforms::Projection);
    t.LoadIdentity();
    t.PerspectiveX(90.0, 16.0 / 9.0, NearZ, farview::FarZ);
    t.reversedZ = true;
    const sa12::M4 reversedProj = t.ShaderProjection();
    t.reversedZ = false;
    const sa12::M4 stockProj = t.ShaderProjection();

    // A viewer in one corner of the map looking across it, slightly off the axes so every matrix entry takes part.
    Eye e = { { -15800.0f, -15500.0f, 900.0f }, {}, {}, {} };
    const float dir[3] = { 0.70f, 0.71f, -0.02f };
    const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    for (int i = 0; i < 3; i++) e.forward[i] = dir[i] / len;
    const float worldUp[3] = { 0, 0, 1 };
    e.right[0] = e.forward[1] * worldUp[2] - e.forward[2] * worldUp[1];
    e.right[1] = e.forward[2] * worldUp[0] - e.forward[0] * worldUp[2];
    e.right[2] = e.forward[0] * worldUp[1] - e.forward[1] * worldUp[0];
    const float rl = std::sqrt(e.right[0] * e.right[0] + e.right[1] * e.right[1] + e.right[2] * e.right[2]);
    for (float& c : e.right) c /= rl;
    e.up[0] = e.right[1] * e.forward[2] - e.right[2] * e.forward[1];
    e.up[1] = e.right[2] * e.forward[0] - e.right[0] * e.forward[2];
    e.up[2] = e.right[0] * e.forward[1] - e.right[1] * e.forward[0];

    const sa12::M4 view = ViewMatrix(e);
    const sa12::M4 reversed = sa12::Mul(view, reversedProj), stock = sa12::Mul(view, stockProj);
    const auto depthAt = [&](const sa12::M4& viewProj, float distance) {
        const float p[3] = { e.position[0] + e.forward[0] * distance, e.position[1] + e.forward[1] * distance, e.position[2] + e.forward[2] * distance };
        float z, w;
        Clip(viewProj, p, &z, &w);
        return z / w;
    };

    Check(std::fabs(depthAt(reversed, NearZ) - 1.0f) < 1e-4f, "the near plane is at depth 1");
    bool falling = true;
    float last = 2.0f;
    for (float d = NearZ; d < farview::FarZ * 0.999f; d *= 1.01f)
    {
        const float depth = depthAt(reversed, d);
        falling &= depth < last && depth > 0.0f;
        last = depth;
    }
    Check(falling, "depth falls with distance and stays above 0 out to the far plane");
    const float atLongestLine = depthAt(reversed, farview::FarZ * 0.999f), beyond = depthAt(reversed, farview::FarZ * 1.01f);
    printf("    depth at 0.999 x far: %.3g, at 1.01 x far: %.3g\n", atLongestLine, beyond);
    Check(atLongestLine > 0.0f && beyond < 0.0f, "the far plane clips just past the map's longest line, not before it");

    // Surfaces one unit apart far away: every step of one unit from 50000 to 50100 lowers the float depth the shader writes, so the
    // order holds whatever the rounding. A 24-bit buffer's step there, from the exact stock depth zf / (zf - zn) * (1 - zn / d):
    // d^2 * (zf - zn) / (zn * zf) / 2^24.
    bool ordered = true;
    for (int k = 0; k < 100; k++) ordered &= depthAt(reversed, 50000.0f + float(k + 1)) < depthAt(reversed, 50000.0f + float(k));
    Check(ordered, "from 50000 units on, each unit farther gives a smaller depth (reversed float)");
    const double zf = farview::FarZ, step24 = 50000.0 * 50000.0 * (zf - NearZ) / (NearZ * zf) / 16777216.0;
    printf("    a 24-bit stock buffer's step at 50000 units: %.1f units\n", step24);
    Check(step24 > 10.0, "(the stock 24-bit buffer cannot: the reason far geometry needs gfx_reversed_z)");
    const double stepAt1000 = 1000.0 * 1000.0 * (zf - NearZ) / (NearZ * zf) / 16777216.0;
    const double stockFar = 16384.0 * 1.73205080757, stockStepAt1000 = 1000.0 * 1000.0 * (stockFar - NearZ) / (NearZ * stockFar) / 16777216.0;
    printf("    24-bit step at 1000 units: %.4f units with the new far plane, %.4f with stock's 28377\n", stepAt1000, stockStepAt1000);
    Check(stepAt1000 < stockStepAt1000 * 1.001, "the larger far plane costs the stock buffer no precision near the viewer");
}

// ---- 3. far LOD and the sub-pixel test --------------------------------------------------------

static void TestFarLod()
{
    printf("far LOD of our studiorender\n");
    sr::StudioLodData lods[5] = {};
    const float switches[5] = { 0.0f, 20.0f, 40.0f, 60.0f, -1.0f };   // the last is a shadow LOD
    for (int i = 0; i < 5; i++) lods[i].switchPoint = switches[i];
    sr::StudioHardwareData hardware = {};
    hardware.numLods = 5;
    hardware.lods = lods;

    const auto sizeFor = [](float metric) { return 100.0f / metric; };
    bool nearSame = true;
    for (float metric = 0.5f; metric <= sr::kFarLodStart; metric += 0.5f)
    {
        const float size = sizeFor(metric);
        nearSame &= sr::farModelLod(hardware, 0, size) == sr::computeModelLod(hardware, size, nullptr);
    }
    Check(nearSame, "up to kFarLodStart the switch points decide as stock does");
    Check(sr::computeModelLod(hardware, sizeFor(35.0f), nullptr) == 1 && sr::farModelLod(hardware, 0, sizeFor(35.0f)) == 2,
          "at metric 35 (scaled to 49) the prop takes LOD 2 where stock keeps LOD 1");
    Check(sr::computeModelLod(hardware, sizeFor(50.0f), nullptr) == 2 && sr::farModelLod(hardware, 0, sizeFor(50.0f)) == 3,
          "at metric 50 (doubled to 100) the last LOD where stock keeps LOD 2");
    Check(sr::farModelLod(hardware, 0, sizeFor(10000.0f)) == 3, "very far: the last LOD, never the shadow LOD");
    Check(sr::farModelLod(hardware, 3, sizeFor(5.0f)) == 3, "never a LOD below the one asked for");
    Check(sr::farModelLod(hardware, sr::kLodShadow, sizeFor(5.0f)) == sr::kLodShadow
              && sr::farModelLod(hardware, sr::kLodComputed, sizeFor(5.0f)) == sr::kLodComputed,
          "a shadow or computed LOD request is passed on");
    bool monotonic = true;
    int previous = 0;
    for (float metric = 0.5f; metric < 400.0f; metric *= 1.02f)
    {
        const int lod = sr::farModelLod(hardware, 0, sizeFor(metric));
        monotonic &= lod >= previous;
        previous = lod;
    }
    Check(monotonic, "the LOD never goes back up as a prop moves away");

    Check(sr::coversLessThanOnePixel(0.09f, 10.0f) && !sr::coversLessThanOnePixel(0.11f, 10.0f), "a radius 10 prop is skipped under one pixel only");
}

int main()
{
    TestSites();
    TestFullBatches();
    TestReversedDepth();
    TestFarLod();
    printf(g_fail ? "farviewtest: %d FAILED\n" : "farviewtest: all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
