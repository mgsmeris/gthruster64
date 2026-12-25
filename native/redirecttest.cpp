// Offline test of redirect.h (build-tests.cmd, run: obj\redirecttest.exe). A game folder is
// built in the temp folder: stand-ins for engine.dll, client.dll and the five stock DLLs in
// bin\win64, and our copies (a different stand-in with a build list) in gthruster64\bin\win64.
// Each case arms the redirect and loads a stock DLL through all four LoadLibrary functions. The
// DLLs our replacements need beside them (g64stream.dll, g64render.dll) are plain stand-ins here.
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <vector>
#include "redirect.h"

namespace
{
constexpr int StockFake = 1;
constexpr int OurFake = 2;
const wchar_t* const Names[] = { L"filesystem_stdio.dll", L"materialsystem.dll", L"shaderapidx9.dll", L"studiorender.dll", L"datacache.dll" };
const wchar_t* const Support[] = { L"g64stream.dll", L"g64render.dll" };
const char* const Keys[] = { "mod_filesystem", "mod_materialsystem", "mod_shaderapi", "mod_studiorender", "mod_datacache" };
constexpr char Placeholder[] = "G64-BUILD-LIST-PLACEHOLDER";
constexpr size_t PlaceholderArray = 1024;

std::set<std::string> g_on;
std::vector<std::string> g_lines;
int g_failed;

bool SwitchOn(const char* key) { return g_on.count(key) != 0; }

void Log(const char* format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    g_lines.push_back(line);
}

void Check(bool ok, const std::string& what)
{
    printf("  %s: %s\n", ok ? "ok" : "FAILED", what.c_str());
    if (!ok) g_failed++;
}

int LinesWith(const std::string& text)
{
    int n = 0;
    for (const std::string& l : g_lines) n += l.find(text) != std::string::npos;
    return n;
}

struct Folders
{
    std::wstring root, game, stock, ours, other, fakeStock, fakeOurs;
};

std::wstring Path(const Folders& f, const wchar_t* rel) { return gtl::Join(f.game, rel); }
std::wstring StockPath(const Folders& f, const wchar_t* name) { return gtl::Join(f.stock, name); }

bool PatchBuildList(const std::wstring& file, const std::string& list)
{
    std::string bytes;
    if (!gtl::ReadAll(file, bytes)) return false;
    size_t at = bytes.find(Placeholder);
    if (at == std::string::npos || at + PlaceholderArray > bytes.size() || list.size() >= PlaceholderArray) return false;
    bytes.replace(at, PlaceholderArray, PlaceholderArray, '\0');
    bytes.replace(at, list.size(), list);
    return gtl::WriteAll(file, bytes);
}

// The list a replacement of this name carries: the files as the game folder has them now.
std::string BuildList(const Folders& f, const wchar_t* name)
{
    std::string list;
    for (const std::wstring& rel : { std::wstring(L"bin\\win64\\engine.dll"), std::wstring(L"garrysmod\\bin\\win64\\client.dll"), L"bin\\win64\\" + std::wstring(name) })
        list += gtl::Sha256File(Path(f, rel.c_str())) + " " + gtl::Narrow(rel) + "\n";
    return list;
}

// A fresh game folder; the replacement or support DLL of any name in `without` is left out.
bool BuildGame(const Folders& f, const std::set<std::wstring>& without = {})
{
    gtl::MakeDirs(f.stock);
    gtl::MakeDirs(f.ours);
    gtl::MakeDirs(f.other);
    gtl::MakeDirs(Path(f, L"xbin\\win64"));
    gtl::MakeDirs(Path(f, L"garrysmod\\bin\\win64"));
    bool ok = gtl::WriteAll(StockPath(f, L"engine.dll"), "engine") && gtl::WriteAll(Path(f, L"garrysmod\\bin\\win64\\client.dll"), "client");
    for (const wchar_t* name : Names)
    {
        ok &= gtl::CopyOver(f.fakeStock, StockPath(f, name));
        ok &= gtl::CopyOver(f.fakeStock, gtl::Join(f.other, name));
        ok &= gtl::CopyOver(f.fakeStock, gtl::Join(Path(f, L"xbin\\win64"), name));
    }
    for (const wchar_t* name : Names)
    {
        const std::wstring ours = gtl::Join(f.ours, name);
        DeleteFileW(ours.c_str());
        if (without.count(name)) continue;
        ok &= gtl::CopyOver(f.fakeOurs, ours) && PatchBuildList(ours, BuildList(f, name));
    }
    for (const wchar_t* name : Support)
    {
        const std::wstring support = gtl::Join(f.ours, name);
        DeleteFileW(support.c_str());
        if (!without.count(name)) ok &= gtl::CopyOver(f.fakeStock, support);
    }
    return ok;
}

enum class Call { LoadW, LoadA, LoadExW, LoadExA };

// An export as a module that loads after the redirect is armed gets it: this exe's own imports
// were bound before, as gmod_win64.exe's are.
template <class Fn> Fn Export(const char* name)
{
    return reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name));
}

// Which stand-in the loader gives for this request: StockFake, OurFake, or 0 when it fails.
int WhichLoads(Call call, const std::wstring& request)
{
    char narrow[MAX_PATH];
    WideCharToMultiByte(CP_ACP, 0, request.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
    HMODULE m = nullptr;
    switch (call)
    {
    case Call::LoadW: m = Export<decltype(&LoadLibraryW)>("LoadLibraryW")(request.c_str()); break;
    case Call::LoadA: m = Export<decltype(&LoadLibraryA)>("LoadLibraryA")(narrow); break;
    case Call::LoadExW: m = Export<decltype(&LoadLibraryExW)>("LoadLibraryExW")(request.c_str(), nullptr, 0); break;
    case Call::LoadExA: m = Export<decltype(&LoadLibraryExA)>("LoadLibraryExA")(narrow, nullptr, 0); break;
    }
    if (!m) return 0;
    auto which = reinterpret_cast<int (*)()>(GetProcAddress(m, "G64FakeWhich"));
    int result = which ? which() : 0;
    FreeLibrary(m);
    return result;
}

constexpr Call AllCalls[] = { Call::LoadW, Call::LoadA, Call::LoadExW, Call::LoadExA };

// True when every name loads as `want` through every function, from the full stock path.
bool AllLoad(const Folders& f, int want, const std::set<std::wstring>& except = {})
{
    for (const wchar_t* name : Names)
        for (Call c : AllCalls)
            if (!except.count(name) && WhichLoads(c, StockPath(f, name)) != want) return false;
    return true;
}

void Start(const std::set<std::string>& on)
{
    g_on = on;
    g_lines.clear();
}

std::set<std::string> AllSwitches() { return { std::begin(Keys), std::end(Keys) }; }

// A fresh start of the redirect for one case: the folders are rebuilt by the caller.
bool ArmFor(const Folders& f)
{
    return redirect::Arm((f.game + L"\\gthruster64\\").c_str(), SwitchOn, Log);
}

void CaseSwitchesOff(const Folders& f)
{
    printf("every switch 0\n");
    Check(BuildGame(f), "game folder built");
    Start({});
    Check(!ArmFor(f), "nothing is hooked");
    Check(AllLoad(f, StockFake), "every DLL loads from the game folder");
    Check(LinesWith("every mod_* switch is 0") == 1, "logged once");
}

void CaseRedirect(const Folders& f)
{
    printf("switches on, build listed\n");
    const FARPROC before = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    Check(BuildGame(f), "game folder built");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW") == before, "kernel32's LoadLibraryW is the address every process has");
    Check(AllLoad(f, OurFake), "all five DLLs: our file through LoadLibraryW/A and LoadLibraryExW/A, from the game's path");
    SetDllDirectoryW(f.stock.c_str());
    int bare = 0;
    for (const wchar_t* name : Names) bare += WhichLoads(Call::LoadW, name) == OurFake;
    SetDllDirectoryW(nullptr);
    Check(bare == 5, "bare names give our files");
    Check(LinesWith(" -> ") == 5, "each redirect logged once, after 40 loads");
    for (const wchar_t* name : Names) Check(WhichLoads(Call::LoadW, gtl::Join(f.other, name)) == StockFake, "a path outside bin\\win64 is left alone");
    Check(WhichLoads(Call::LoadExW, gtl::Join(Path(f, L"xbin\\win64"), Names[1])) == StockFake, "xbin\\win64 is not bin\\win64");
    Check(WhichLoads(Call::LoadExW, gtl::Join(f.ours, Names[1])) == OurFake, "our own path loads as itself");

    redirect::Disarm();
    Check(AllLoad(f, StockFake), "after disarm every DLL loads from the game folder");
}

void CaseOneSwitchOff(const Folders& f)
{
    printf("one switch off\n");
    Check(BuildGame(f), "game folder built");
    std::set<std::string> on = AllSwitches();
    on.erase("mod_shaderapi");   // no other replacement needs it
    Start(on);
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake, { Names[0], Names[1], Names[3], Names[4] }), "shaderapidx9.dll stays the game's");
    Check(AllLoad(f, OurFake, { Names[2] }), "the other four are ours");
    Check(LinesWith("mod_shaderapi is 0") == 1, "refusal logged once with its reason");
    redirect::Disarm();
}

void CaseWrongBuild(const Folders& f)
{
    printf("a game file not in the list\n");
    Check(BuildGame(f), "game folder built");
    Check(gtl::WriteAll(Path(f, L"garrysmod\\bin\\win64\\client.dll"), "client, updated"), "client.dll replaced");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake), "every DLL loads from the game folder");
    Check(LinesWith("build unknown: garrysmod\\bin\\win64\\client.dll") == 5, "build unknown logged once per DLL");
    redirect::Disarm();

    Check(BuildGame(f), "game folder built again");
    Check(gtl::CopyOver(f.fakeStock, StockPath(f, L"engine.dll")), "engine.dll replaced");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake), "engine.dll not listed: every DLL loads from the game folder");
    redirect::Disarm();

    Check(BuildGame(f), "game folder built again");
    std::string bytes;
    Check(gtl::ReadAll(StockPath(f, Names[1]), bytes) && gtl::WriteAll(StockPath(f, Names[1]), bytes + "x"), "the stock materialsystem.dll changed");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(WhichLoads(Call::LoadW, StockPath(f, Names[1])) == StockFake, "the changed stock DLL is not replaced");
    Check(WhichLoads(Call::LoadW, StockPath(f, Names[3])) == StockFake, "nor is studiorender.dll, which needs it");
    Check(AllLoad(f, OurFake, { Names[1], Names[3] }), "the other three still are");
    Check(LinesWith("build unknown: bin\\win64\\materialsystem.dll") == 2, "logged once for each of the two");
    redirect::Disarm();
}

void CaseFileMissing(const Folders& f)
{
    printf("our file missing\n");
    Check(BuildGame(f, { Names[4] }), "game folder built without our datacache.dll");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake, { Names[0], Names[1], Names[2], Names[3] }), "datacache.dll stays the game's");
    Check(AllLoad(f, OurFake, { Names[4] }), "the other four are ours");
    Check(LinesWith("file missing") == 1, "logged once");
    redirect::Disarm();
}

void CaseNoBuildList(const Folders& f)
{
    printf("our file without a build list\n");
    Check(BuildGame(f), "game folder built");
    Check(gtl::CopyOver(f.fakeStock, gtl::Join(f.ours, Names[2])), "our shaderapidx9.dll has no G64TestedBuilds export");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(WhichLoads(Call::LoadExA, StockPath(f, Names[2])) == StockFake, "shaderapidx9.dll stays the game's");
    Check(LinesWith("has no readable G64TestedBuilds export") == 1, "logged once");
    redirect::Disarm();
}

void CaseDependencies(const Folders& f)
{
    printf("a module without what it depends on\n");
    Check(BuildGame(f), "game folder built");
    std::set<std::string> on = AllSwitches();
    on.erase("mod_filesystem");
    Start(on);
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake, { Names[1], Names[2], Names[3] }), "datacache.dll stays the game's when mod_filesystem is 0, and so does filesystem_stdio.dll");
    Check(AllLoad(f, OurFake, { Names[0], Names[4] }), "the material system, the shader API and studiorender are ours");
    Check(LinesWith("datacache.dll needs our filesystem_stdio.dll: mod_filesystem is 0") == 1, "the reason is logged once");
    redirect::Disarm();

    Check(BuildGame(f), "game folder built");
    on = AllSwitches();
    on.erase("mod_materialsystem");
    Start(on);
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake, { Names[0], Names[2], Names[4] }), "studiorender.dll stays the game's when mod_materialsystem is 0, and so does materialsystem.dll");
    Check(AllLoad(f, OurFake, { Names[1], Names[3] }), "the file system, the shader API and the data cache are ours");
    Check(LinesWith("studiorender.dll needs our materialsystem.dll: mod_materialsystem is 0") == 1, "the reason is logged once");
    redirect::Disarm();

    Check(BuildGame(f, { L"g64stream.dll" }), "game folder built without g64stream.dll");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake, { Names[2] }), "without g64stream.dll the file system, the material system, studiorender and the data cache stay the game's");
    Check(AllLoad(f, OurFake, { Names[0], Names[1], Names[3], Names[4] }), "the shader API, which does not read through it, is ours");
    Check(LinesWith("g64stream.dll, which filesystem_stdio.dll needs beside it") == 1, "the missing file is logged for the file system");
    Check(LinesWith("g64stream.dll, which datacache.dll needs beside it") == 1, "and for the data cache");
    redirect::Disarm();

    Check(BuildGame(f, { L"g64render.dll" }), "game folder built without g64render.dll");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(AllLoad(f, StockFake, { Names[0], Names[4] }), "without g64render.dll the material system, the shader API and studiorender stay the game's");
    Check(AllLoad(f, OurFake, { Names[1], Names[2], Names[3] }), "the file system and the data cache are ours");
    Check(LinesWith("g64render.dll, which") == 3, "logged once per module that needs it");
    redirect::Disarm();

    Check(BuildGame(f, { Names[0] }), "game folder built without our filesystem_stdio.dll");
    Start(AllSwitches());
    Check(ArmFor(f), "armed");
    Check(WhichLoads(Call::LoadW, StockPath(f, Names[4])) == StockFake, "datacache.dll stays the game's when our file system file is missing");
    Check(LinesWith("datacache.dll needs our filesystem_stdio.dll: file missing") == 1, "with the reason");
    redirect::Disarm();
}

void CaseOriginalMode(const Folders& f)
{
    printf("original mode\n");
    Check(BuildGame(f), "game folder built");
    SetEnvironmentVariableW(L"GT64_LAUNCH", L"off");
    Start(AllSwitches());
    Check(!ArmFor(f), "nothing is hooked");
    Check(AllLoad(f, StockFake), "every DLL loads from the game folder");
    Check(LinesWith("original mode") == 1, "logged once");
    SetEnvironmentVariableW(L"GT64_LAUNCH", nullptr);
}
}   // namespace

int wmain()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    wchar_t self[MAX_PATH], temp[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    GetTempPathW(MAX_PATH, temp);
    Folders f;
    f.root = gtl::Join(temp, L"g64-redirect-test-" + std::to_wstring(GetCurrentProcessId()));
    f.game = gtl::Join(f.root, L"GarrysMod");
    f.stock = gtl::Join(f.game, L"bin\\win64");
    f.ours = gtl::Join(f.game, L"gthruster64\\bin\\win64");
    f.other = gtl::Join(f.game, L"other");
    f.fakeStock = gtl::Join(gtl::DirOf(self), L"redirectfake-stock.dll");
    f.fakeOurs = gtl::Join(gtl::DirOf(self), L"redirectfake-ours.dll");
    if (!gtl::Exists(f.fakeStock) || !gtl::Exists(f.fakeOurs)) { printf("the stand-in DLLs are not next to the test: run build-tests.cmd\n"); return 2; }

    CaseSwitchesOff(f);
    CaseRedirect(f);
    CaseOneSwitchOff(f);
    CaseWrongBuild(f);
    CaseFileMissing(f);
    CaseNoBuildList(f);
    CaseDependencies(f);
    CaseOriginalMode(f);

    std::filesystem::remove_all(f.root);

    printf(g_failed ? "FAIL (%d)\n" : "PASS\n", g_failed);
    return g_failed ? 1 : 0;
}
