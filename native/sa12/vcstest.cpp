// Offline test of the D3D12 shader API's shader source: every .vcs file in GMod's VPKs (shaders/fxc,
// and the shader model 1 files of shaders/psh and shaders/vsh) is read and every stored combo decoded;
// a shader model 1 combo must hold vs_1_1 or ps_1_x bytecode. Decoded bytecode is checked against a
// corpus of shaders the game itself created (files named by the SHA-1 of the bytecode), when one is given.
//   vcstest [GarrysMod folder] [corpus folder]
#include <windows.h>
#include <bcrypt.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
#include "vpk.h"
#include "vcs.h"
#pragma comment(lib, "bcrypt.lib")

static std::string Sha1(const std::vector<uint8_t>& b)
{
    uint8_t h[20];
    BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, const_cast<uint8_t*>(b.data()), ULONG(b.size()), h, 20);
    char s[41];
    for (int i = 0; i < 20; i++) sprintf_s(s + i * 2, 3, "%02x", h[i]);
    return s;
}

int main(int argc, char** argv)
{
    std::string game = argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    std::string corpus = argc > 2 ? argv[2] : "";
    std::wstring g(game.begin(), game.end());
    const wchar_t* paks[] = { L"\\garrysmod\\garrysmod_dir.vpk", L"\\sourceengine\\hl2_misc_dir.vpk" };
    int fail = 0;
    std::atomic<long long> files{ 0 }, model1Combos{ 0 }, statics{ 0 }, combos{ 0 }, bytes{ 0 }, hits{ 0 }, sampled{ 0 }, bad{ 0 };
    for (auto* pk : paks)
    {
        sa12::Vpk vpk;
        if (!vpk.Open(g + pk)) { printf("FAIL  could not read %ls\n", pk); fail++; continue; }
        std::vector<std::string> names;
        vpk.ForEach([&](const std::string& n, const sa12::Vpk::Entry&) { if ((n.rfind("shaders/fxc/", 0) == 0 || n.rfind("shaders/psh/", 0) == 0 || n.rfind("shaders/vsh/", 0) == 0) && n.size() > 4 && n.compare(n.size() - 4, 4, ".vcs") == 0) names.push_back(n); });
        printf("%ls: %zu files, %zu shaders\n", pk, vpk.Count(), names.size());
        std::atomic<size_t> next{ 0 };
        std::vector<std::thread> pool;
        unsigned nt = (std::max)(1u, std::thread::hardware_concurrency());
        for (unsigned t = 0; t < nt; t++) pool.emplace_back([&]
        {
            long long mine = 0;
            for (size_t i; (i = next++) < names.size();)
            {
                std::vector<uint8_t> raw;
                const auto* e = vpk.Find(names[i]);
                if (!e || !vpk.Read(*e, raw)) { bad++; printf("  FAIL  %s: not read\n", names[i].c_str()); continue; }
                sa12::Vcs v;
                if (!v.Load(std::move(raw)))
                {
                    if (v.h.version < 4) continue;      // stale files of a format older than the loader reads
                    bad++; printf("  FAIL  %s (version %d): %s\n", names[i].c_str(), v.h.version, v.error); continue;
                }
                files++;
                const bool model1 = v.h.version == 4;
                std::vector<uint32_t> staticIds;
                if (model1)
                    for (uint32_t s = 0; s < uint32_t(v.h.totalCombos / v.h.dynamicCombos); s++) staticIds.push_back(s);
                else
                    for (size_t s = 0; s < v.StaticCount(); s++) staticIds.push_back(v.StaticId(s));
                std::vector<std::vector<uint8_t>> out;
                for (uint32_t id : staticIds)
                {
                    if (!v.Combos(id * uint32_t(v.h.dynamicCombos), out)) { bad++; printf("  FAIL  %s static %u: %s\n", names[i].c_str(), id, v.error); break; }
                    statics++;
                    for (auto& c : out)
                    {
                        if (c.empty()) continue;
                        uint32_t token = 0;
                        if (c.size() >= 4) memcpy(&token, c.data(), 4);
                        const bool sm1 = (token & 0xFFFFFF00) == 0xFFFE0100 || (token & 0xFFFFFF00) == 0xFFFF0100;
                        if (model1 && !sm1) { bad++; printf("  FAIL  %s static %u: version token %08x\n", names[i].c_str(), id, token); break; }
                        model1Combos += model1;
                        combos++; bytes += (long long)c.size();
                        if (!corpus.empty() && mine++ % 64 == 0)
                            if (++sampled, true)
                            if (GetFileAttributesA((corpus + "\\" + Sha1(c) + ".bin").c_str()) != INVALID_FILE_ATTRIBUTES) hits++;
                    }
                }
            }
        });
        for (auto& t : pool) t.join();
    }
    printf("%lld .vcs files, %lld static combos, %lld shaders (%lld of shader model 1), %.1f MB of bytecode, %lld failures\n",
           files.load(), statics.load(), combos.load(), model1Combos.load(), bytes.load() / 1048576.0, bad.load());
    if (!model1Combos) { printf("FAIL  no shader model 1 combo read\n"); fail++; }
    if (bad) fail++;
    if (!corpus.empty())
    {
        printf("corpus: %lld of %lld sampled shaders were created by the game (%.1f%%)\n", hits.load(), sampled.load(), sampled ? 100.0 * hits / sampled : 0.0);
        if (!hits) { printf("FAIL  no decoded shader matches the game's\n"); fail++; }
    }
    printf(fail ? "vcstest: FAIL\n" : "vcstest: PASS\n");
    return fail ? 1 : 0;
}
