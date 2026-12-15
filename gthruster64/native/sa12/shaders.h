// Shader manager of the D3D12 shader API. The shader DLLs name a shader file and a static combo
// index in the shadow state, and a dynamic combo index per draw. Each .vcs file is found as the
// game finds it (loose files in garrysmod\, then garrysmod's VPK, then hl2's), a static combo is
// decoded on first use, and each dynamic combo is turned into Shader Model 5 on first draw: the
// SM2/SM3 bytecode goes through the converter (sm3hlsl.h), which compiles the whole shipped
// corpus, and the result is kept for the session.
#pragma once
#include <windows.h>
#include <d3dcompiler.h>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "vpk.h"
#include "vcs.h"
#include "../sm3hlsl.h"

namespace sa12
{
struct Compiled
{
    std::vector<uint8_t> code;   // SM5 bytecode; empty when the conversion failed
    sm3::Info info;
    uint64_t id = 0;             // unique for the session
};

class ShaderManager
{
public:
    void (*log)(const char*, ...) = nullptr;
    uint64_t compiled = 0, compileMs = 0, failed = 0;

    bool Opened() const { return !loose.empty(); }
    // root: the GarrysMod folder
    void Open(const std::wstring& root)
    {
        loose = root + L"\\garrysmod\\shaders\\fxc\\";
        const wchar_t* paks[] = { L"\\garrysmod\\garrysmod_dir.vpk", L"\\sourceengine\\hl2_misc_dir.vpk" };
        for (auto* p : paks)
        {
            auto v = std::make_unique<Vpk>();
            if (v->Open(root + p)) vpks.push_back(std::move(v));
            else if (log) log("shaderapi12: %ls%ls not read", root.c_str(), p);
        }
    }
    // The Garry's Mod folder: the first folder above the executable that holds
    // garrysmod\gameinfo.txt (gmod_win64.exe sits in it; tools sit in bin\win64).
    static std::wstring GameRoot()
    {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring d(exe);
        for (int up = 0; up < 5; up++)
        {
            size_t s = d.find_last_of(L"\\/");
            if (s == std::wstring::npos) break;
            d.resize(s);
            if (GetFileAttributesW((d + L"\\garrysmod\\gameinfo.txt").c_str()) != INVALID_FILE_ATTRIBUTES) return d;
        }
        return {};
    }

    // Bytecode of a dynamic combo, converted with the given options; nullptr when the file or
    // combo is missing.
    const Compiled* Get(const std::string& file, int staticIndex, int dynamicIndex, bool pixel, const sm3::Options& o)
    {
        std::lock_guard<std::mutex> g(lock);
        Static* s = Find(file, staticIndex);
        if (!s || dynamicIndex < 0 || size_t(dynamicIndex) >= s->sm3.size() || s->sm3[size_t(dynamicIndex)].empty()) return nullptr;
        auto& slot = s->variants[{ dynamicIndex, OptionsKey(o) }];
        if (!slot) slot = Convert(s->sm3[size_t(dynamicIndex)], pixel, o, file, staticIndex, dynamicIndex);
        return slot.get();
    }

    bool Has(const std::string& file) { std::lock_guard<std::mutex> g(lock); return File(file) != nullptr; }

private:
    struct Static
    {
        std::vector<std::vector<uint8_t>> sm3;                        // per dynamic combo
        std::map<std::pair<int, uint64_t>, std::unique_ptr<Compiled>> variants;   // (dynamic combo, options)
    };
    struct FileEntry { std::unique_ptr<Vcs> vcs; std::map<int, std::unique_ptr<Static>> statics; bool missing = false; };

    std::wstring loose;
    std::vector<std::unique_ptr<Vpk>> vpks;
    std::unordered_map<std::string, FileEntry> files;
    std::mutex lock;
    pD3DCompile compile = nullptr;
    uint64_t nextId = 0;

public:
    static uint64_t OptionsKey(const sm3::Options& o)
    {
        // alpha func 4 bits, fog 3, clip planes 6, shadow samplers 16, unsigned and signed vertex inputs 16 each
        return uint64_t(o.alphaFunc & 15) | (uint64_t(o.fog & 7) << 4) | (uint64_t(o.clipMask & 63) << 7) | (uint64_t(o.shadowMask & 0xFFFF) << 13)
             | (uint64_t(o.uintInputs & 0xFFFF) << 29) | (uint64_t(o.sintInputs & 0xFFFF) << 45);
    }
private:

    FileEntry* File(const std::string& name)
    {
        auto it = files.find(name);
        if (it != files.end()) return it->second.missing ? nullptr : &it->second;
        FileEntry& f = files[name];
        std::vector<uint8_t> bytes;
        if (!Read(name + ".vcs", bytes)) { f.missing = true; if (log) log("shaderapi12: shader file %s.vcs not found", name.c_str()); return nullptr; }
        f.vcs = std::make_unique<Vcs>();
        if (!f.vcs->Load(std::move(bytes))) { f.missing = true; if (log) log("shaderapi12: %s.vcs: %s", name.c_str(), f.vcs->error); return nullptr; }
        return &f;
    }

    bool Read(const std::string& file, std::vector<uint8_t>& out)
    {
        std::wstring w(file.begin(), file.end());
        FILE* fp = nullptr;
        if (!_wfopen_s(&fp, (loose + w).c_str(), L"rb") && fp)
        {
            fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
            out.resize(size_t(n > 0 ? n : 0));
            bool ok = n > 0 && fread(out.data(), 1, out.size(), fp) == out.size();
            fclose(fp);
            if (ok) return true;
        }
        for (auto& v : vpks)
            if (const auto* e = v->Find("shaders/fxc/" + file)) return v->Read(*e, out);
        return false;
    }

    Static* Find(const std::string& name, int staticIndex)
    {
        FileEntry* f = File(name);
        if (!f) return nullptr;
        auto& s = f->statics[staticIndex];
        if (!s)
        {
            s = std::make_unique<Static>();
            if (!f->vcs->Combos(uint32_t(staticIndex), s->sm3) && log) log("shaderapi12: %s.vcs static %d: %s", name.c_str(), staticIndex, f->vcs->error);
        }
        return s.get();
    }

public:
    // HLSL made here (fixed-function emulation) to SM5, with the given reflection info.
    std::unique_ptr<Compiled> CompileHlsl(const std::string& hlsl, bool pixel, const char* name, const sm3::Info& info)
    {
        std::lock_guard<std::mutex> g(lock);
        auto c = std::make_unique<Compiled>();
        c->id = ++nextId;
        c->info = info;
        if (!compile)
        {
            HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
            compile = m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
        }
        if (!compile) { failed++; return c; }
        ID3DBlob *b = nullptr, *m = nullptr;
        if (SUCCEEDED(compile(hlsl.data(), hlsl.size(), name, nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &m)))
            c->code.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize());
        else
        {
            failed++;
            if (log) log("shaderapi12: %s: compile failed: %.300s", name, m ? static_cast<char*>(m->GetBufferPointer()) : "?");
        }
        if (b) b->Release();
        if (m) m->Release();
        compiled++;
        return c;
    }

private:
    std::unique_ptr<Compiled> Convert(const std::vector<uint8_t>& bytes, bool pixel, const sm3::Options& o, const std::string& file, int st, int dyn)
    {
        auto c = std::make_unique<Compiled>();
        c->id = ++nextId;
        LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
        if (!compile)
        {
            HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
            compile = m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
        }
        std::string hlsl, err;
        bool translated = sm3::Translate(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / 4, o, hlsl, c->info, err);
        // SA12_DUMP=<folder>: every translated shader's HLSL goes there (debugging)
        if (const char* dump = getenv("SA12_DUMP"); dump && *dump && translated)
        {
            char path[600];
            snprintf(path, sizeof path, "%s\\%s_%d_%d_%llx.hlsl", dump, file.c_str(), st, dyn, (unsigned long long)c->id);
            if (FILE* f = fopen(path, "wb")) { fwrite(hlsl.data(), 1, hlsl.size(), f); fclose(f); }
        }
        if (!translated)
        {
            failed++;
            if (log) log("shaderapi12: %s static %d dynamic %d: conversion failed: %s", file.c_str(), st, dyn, err.c_str());
        }
        else if (compile)
        {
            ID3DBlob *b = nullptr, *m = nullptr;
            if (SUCCEEDED(compile(hlsl.data(), hlsl.size(), file.c_str(), nullptr, nullptr, "main", pixel ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &m)))
                c->code.assign(static_cast<uint8_t*>(b->GetBufferPointer()), static_cast<uint8_t*>(b->GetBufferPointer()) + b->GetBufferSize());
            else
            {
                failed++;
                if (log) log("shaderapi12: %s static %d dynamic %d: compile failed: %.300s", file.c_str(), st, dyn, m ? static_cast<char*>(m->GetBufferPointer()) : "?");
            }
            if (b) b->Release();
            if (m) m->Release();
        }
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        compiled++;
        compileMs += uint64_t((t1.QuadPart - t0.QuadPart) * 1000 / fq.QuadPart);
        return c;
    }
};
}  // namespace sa12
