// Shader translator test (sm3hlsl.h), stage 2 of the D3D12 backend.
//
// Every shader of the corpus (shadercorpus.py: the bytecode GMod ships) is translated to
// HLSL and compiled with the system d3dcompiler_47.dll to vs_5_0 / ps_5_0, on all cores.
// ps 1.x shaders are compiled with each texture type on every stage, and later pixel shaders with a cube
// or volume sampler also with a shadow map in every slot (a slot keeps the texture of an earlier draw).
// Failures are grouped by reason, with one example each.
//
//   shadertest <corpus folder> [step]     step N: every Nth shader (default 1: all)
//   shadertest <corpus folder> --digest    a hash of all translations, to compare before and after a change of the translator
//   shadertest <corpus folder> --show <sha1> [alpha] [fog] [shadowmask]
//
// Exit code 0 when every shader (models 1.1-3.0) translates and compiles.
#include <windows.h>
#include <d3dcompiler.h>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <algorithm>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "sm3hlsl.h"

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static CompileFn g_compile;

struct Entry { std::string sha, kind, ver, file; };

static bool ReadFileAll(const std::string& path, std::vector<uint32_t>& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string s((std::istreambuf_iterator<char>(f)), {});
    out.assign((s.size() + 3) / 4, 0);
    memcpy(out.data(), s.data(), s.size());
    return true;
}

static std::string FirstLine(const std::string& s)
{
    std::string l = s.substr(0, s.find('\n'));
    // drop the "file(line,col): " prefix so equal errors group together
    size_t p = l.find("): ");
    if (p != std::string::npos) l = l.substr(p + 3);
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
    return l;
}

// Translates and compiles one shader. Empty on success, else the reason.
static std::string One(const std::vector<uint32_t>& code, const sm3::Options& o, std::string* hlslOut = nullptr, sm3::Info* infoOut = nullptr)
{
    std::string hlsl, err;
    sm3::Info info;
    if (!sm3::Translate(code.data(), code.size(), o, hlsl, info, err)) return "translate: " + err;
    if (hlslOut) *hlslOut = hlsl;
    if (infoOut) *infoOut = info;
    // constIB clear: the device skips writing ci[] and cb, so the shader must not read them
    if (!info.constIB)
    {
        size_t uses = 0;
        for (size_t p = hlsl.find("ci["); p != std::string::npos; p = hlsl.find("ci[", p + 1)) uses++;
        if (uses > 1 || hlsl.find("(cb ") != std::string::npos) return "info: integer or bool constants read with constIB clear";
    }
    ID3DBlob *blob = nullptr, *msg = nullptr;
    HRESULT hr = g_compile(hlsl.data(), hlsl.size(), "d9", nullptr, nullptr, "main", info.pixel ? "ps_5_0" : "vs_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &msg);
    std::string why;
    if (FAILED(hr)) why = "compile: " + (msg ? FirstLine(static_cast<char*>(msg->GetBufferPointer())) : std::string("?"));
    if (blob) blob->Release();
    if (msg) msg->Release();
    return why;
}

static uint32_t SamplersOfType(const sm3::Info& info, bool flat)
{
    uint32_t mask = 0;
    for (int i = 0; i < 16; i++) if ((info.samplers >> i & 1) && (info.samplerType[i] == 0 || info.samplerType[i] == 2) == flat) mask |= 1u << i;
    return mask;
}

// Every shader translated plainly, and with shadow maps in its 2D samplers (hard, and filtered with reversed depth).
static int Digest(const std::string& dir, const std::vector<Entry>& all)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    size_t translations = 0;
    auto add = [&](const std::string& hlsl) { for (unsigned char c : hlsl) hash = (hash ^ c) * 0x100000001b3ull; translations++; };
    for (const Entry& e : all)
    {
        std::vector<uint32_t> code;
        std::string hlsl, err;
        sm3::Info info;
        if (!ReadFileAll(dir + "/" + e.sha + ".bin", code) || !sm3::Translate(code.data(), code.size(), {}, hlsl, info, err)) { printf("FAIL: %s: %s\n", e.sha.c_str(), err.c_str()); return 1; }
        add(hlsl);
        sm3::Options shadow;
        shadow.shadowMask = info.pixel && info.major >= 2 ? SamplersOfType(info, true) : 0;
        if (!shadow.shadowMask) continue;
        for (uint32_t filtered : { 0u, 1u })
        {
            shadow.softShadows = shadow.reversedZ = filtered;
            sm3::Translate(code.data(), code.size(), shadow, hlsl, info, err);
            add(hlsl);
        }
    }
    printf("%zu translations of %zu shaders, digest %016llx\n", translations, all.size(), static_cast<unsigned long long>(hash));
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: shadertest <corpus folder> [step] | --show <sha1> [alpha fog shadowmask]\n"); return 2; }
    std::string dir = argv[1];
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    g_compile = comp ? reinterpret_cast<CompileFn>(GetProcAddress(comp, "D3DCompile")) : nullptr;
    if (!g_compile) { printf("FAIL: no d3dcompiler_47.dll\n"); return 1; }

    if (argc >= 4 && !strcmp(argv[2], "--show"))
    {
        std::vector<uint32_t> code;
        if (!ReadFileAll(dir + "/" + argv[3] + ".bin", code)) { printf("no such shader\n"); return 1; }
        sm3::Options o;
        if (argc > 4) o.alphaFunc = atoi(argv[4]);
        if (argc > 5) o.fog = atoi(argv[5]);
        if (argc > 6) o.shadowMask = strtoul(argv[6], nullptr, 0);
        std::string hlsl;
        std::string why = One(code, o, &hlsl);
        printf("%s\n%s\n", hlsl.c_str(), why.empty() ? "// compiles" : why.c_str());
        return why.empty() ? 0 : 1;
    }

    const bool digest = argc > 2 && !strcmp(argv[2], "--digest");
    int step = argc > 2 ? atoi(argv[2]) : 1;
    if (step < 1) step = 1;
    std::vector<Entry> all;
    {
        std::ifstream idx(dir + "/index.txt");
        std::string line;
        int i = 0;
        while (std::getline(idx, line))
        {
            std::istringstream ls(line);
            Entry e; int n;
            ls >> e.sha >> e.kind >> e.ver >> e.file >> n;
            if (i++ % step) continue;
            all.push_back(e);
        }
    }
    if (all.empty()) { printf("FAIL: empty corpus\n"); return 1; }
    if (digest) return Digest(dir, all);

    std::atomic<size_t> next{ 0 }, ok{ 0 }, shadowed{ 0 };
    std::mutex mu;
    std::map<std::string, std::pair<int, std::string>> fails;   // reason -> count, example
    std::map<std::string, std::pair<int, int>> byModel;         // model -> ok, total
    auto work = [&]
    {
        sm3::Options o;
        for (;;)
        {
            size_t i = next++;
            if (i >= all.size()) return;
            const Entry& e = all[i];
            std::string model = e.kind + e.ver;
            std::vector<uint32_t> code;
            sm3::Info info;
            std::string why = ReadFileAll(dir + "/" + e.sha + ".bin", code) ? One(code, o, nullptr, &info) : "unreadable";
            if (why.empty() && info.pixel && info.major >= 2 && SamplersOfType(info, false))
            {
                sm3::Options stale = o;
                stale.shadowMask = info.samplers & 0xFFFF;
                for (uint32_t filtered : { 0u, 1u })
                {
                    stale.softShadows = filtered;
                    if (why.empty()) why = One(code, stale);
                    if (why.empty()) shadowed++;
                }
            }
            if (why.empty() && e.kind == "ps" && e.ver[0] == '1')
            {
                // ps 1.x take the texture type from the bound texture: every stage a cube, then a volume
                sm3::Options typed = o;
                for (uint32_t type : { uint32_t(sm3::Sm1TextureCube), uint32_t(sm3::Sm1TextureVolume) })
                {
                    typed.sm1Textures = 0;
                    for (int s = 0; s < sm3::Sm1Stages; s++) typed.sm1Textures |= sm3::Sm1TextureBits(s, type);
                    if (why.empty()) why = One(code, typed);
                }
            }
            std::lock_guard<std::mutex> g(mu);
            auto& m = byModel[model];
            m.second++;
            if (why.empty()) { ok++; m.first++; }
            else { auto& f = fails[why]; if (!f.first++) f.second = e.sha + " (" + e.file + ")"; }
            size_t done = ok;
            for (auto& [k, v] : fails) done += v.first;
            if (done % 5000 == 0) printf("  %zu / %zu\n", done, all.size());
        }
    };
    unsigned n = std::thread::hardware_concurrency();
    std::vector<std::thread> th;
    ULONGLONG t0 = GetTickCount64();
    for (unsigned k = 0; k < (n ? n : 4); k++) th.emplace_back(work);
    for (auto& t : th) t.join();
    double secs = (GetTickCount64() - t0) / 1000.0;

    size_t failed = all.size() - ok;
    printf("shader translator: %zu of %zu shaders compile (%zu failed), %.0f s\n", ok.load(), all.size(), failed, secs);
    printf("  %zu variants with a shadow map in every slot, one of them a cube or volume, compile\n", shadowed.load());
    for (auto& [m, v] : byModel) printf("  %-6s %d / %d\n", m.c_str(), v.first, v.second);
    std::vector<std::pair<int, std::string>> order;
    for (auto& [k, v] : fails) order.push_back({ v.first, k });
    std::sort(order.rbegin(), order.rend());
    for (size_t i = 0; i < order.size() && i < 25; i++)
        printf("  %6d  %s\n          e.g. %s\n", order[i].first, order[i].second.c_str(), fails[order[i].second].second.c_str());
    printf(failed ? "FAIL\n" : "PASS\n");
    return failed ? 1 : 0;
}
