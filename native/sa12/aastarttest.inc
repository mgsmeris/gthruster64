// Tests of the start of the anti-aliasing modules (aa_module.h), which runs on a thread of its own while the game goes on. The test
// program is itself such a module (its export G64AaModule), whose start takes as long as a test wants and is refused when it says
// so; the vendors' own modules start beside it. Included by sa12test.cpp after aatest.inc.
#include "aa_module.h"

extern "C" bool Sa12AaModuleStarting(int method);
extern "C" void Sa12UseAaModuleFile(int method, const wchar_t* file);

namespace aastarttest
{
// ---- the stand-in module
std::atomic<bool> mayEnd{ false }, accepted{ false }, calledTwiceAtOnce{ false };
std::atomic<int> callers{ 0 }, starts{ 0 }, stops{ 0 };
std::atomic<DWORD> startThread{ 0 };
struct Call
{
    Call() { if (callers++) calledTwiceAtOnce = true; }
    ~Call() { callers--; }
};
bool ModuleStart(ID3D12Device*, const wchar_t*, void (*log)(const char*))
{
    Call call;
    starts++;
    startThread = GetCurrentThreadId();
    while (!mayEnd) Sleep(1);
    if (!accepted) log("the test's module refuses the card");
    return accepted;
}
G64AaFeature* ModuleCreate(const G64AaFrame*) { return nullptr; }
bool ModuleEvaluate(G64AaFeature*, const G64AaFrame*) { return false; }
void ModuleRelease(G64AaFeature*) {}
void ModuleStop() { Call call; stops++; }
constexpr G64AaModuleApi Module{ G64AaModuleVersion, ModuleStart, ModuleCreate, ModuleEvaluate, ModuleRelease, ModuleStop };

double MsSince(const LARGE_INTEGER& from)
{
    LARGE_INTEGER now, ticks; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&ticks);
    return double(now.QuadPart - from.QuadPart) * 1000.0 / double(ticks.QuadPart);
}

// Frames are presented until no module is starting; the longest of them in milliseconds.
double PresentUntilStarted(IShaderDevice* dev, int& frames, double& tookMs)
{
    constexpr double GiveUpMs = 60000.0;
    LARGE_INTEGER begin; QueryPerformanceCounter(&begin);
    double longest = 0;
    for (frames = 0; (Sa12AaModuleStarting(aatest::Dlaa) || Sa12AaModuleStarting(aatest::Fsr)) && MsSince(begin) < GiveUpMs; frames++)
    {
        LARGE_INTEGER frame; QueryPerformanceCounter(&frame);
        dev->Present();
        longest = (std::max)(longest, MsSince(frame));
        Sleep(1);
    }
    tookMs = MsSince(begin);
    return longest;
}

// Before the test's own device is made: devices with the stand-in as FSR's module, which was chosen before there was a device.
void ModuleStartTests(IShaderDeviceMgr* mgr, HWND window, const ShaderDeviceInfo_t& mode)
{
    using namespace aatest;
    printf("anti-aliasing modules: started beside the game\n");
    char d[256];
    wchar_t path[MAX_PATH];
    const std::wstring self(path, GetModuleFileNameW(nullptr, path, MAX_PATH));
    static const std::wstring selfName = self.substr(self.find_last_of(L'\\') + 1);
    auto* dev = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
    LARGE_INTEGER from;

    Sa12UseAaModuleFile(Fsr, selfName.c_str());
    Sa12SetAaMethod(Fsr);
    QueryPerformanceCounter(&from);
    mgr->SetMode(window, 0, mode);
    const double madeMs = MsSince(from);
    for (int i = 0; i < 5 || (!startThread && i < 5000); i++) { dev->Present(); Sleep(1); }
    QueryPerformanceCounter(&from);
    const bool offered = Sa12AaMethodAvailable(Fsr);
    const double askedMs = MsSince(from);
    snprintf(d, sizeof d, "device made in %.0f ms; asked in %.3f ms, available %d, method %s", madeMs, askedMs, int(offered), Sa12AaMethodName(Sa12GetAaMethod()));
    Check(Sa12AaModuleStarting(Fsr) && offered && askedMs < 5.0 && Sa12GetAaMethod() == Fsr, "a method whose module is starting is offered and kept, without a wait", d);
    Check(startThread != 0 && startThread != GetCurrentThreadId(), "the module starts on another thread");

    mayEnd = true;
    int frames = 0; double tookMs = 0;
    PresentUntilStarted(dev, frames, tookMs);
    snprintf(d, sizeof d, "available %d, method %s", int(Sa12AaMethodAvailable(Fsr)), Sa12AaMethodName(Sa12GetAaMethod()));
    Check(!Sa12AaMethodAvailable(Fsr) && Sa12GetAaMethod() == Smaa, "a method whose module turned out to be refused is not offered, and SMAA takes its place", d);
    Sa12SetAaMethod(Fsr); dev->Present();
    Check(Sa12GetAaMethod() == Smaa, "a refused method cannot be chosen", Sa12AaMethodName(Sa12GetAaMethod()));

    // a device released while the module starts on it: the start is waited for and the module stopped before it starts on the next
    mayEnd = false; accepted = true;
    mgr->SetMode(window, 0, mode);
    const bool starting = Sa12AaModuleStarting(Fsr);
    std::thread later([] { Sleep(300); mayEnd = true; });
    QueryPerformanceCounter(&from);
    mgr->SetMode(window, 0, mode);
    const double againMs = MsSince(from);
    later.join();
    const int stopsBefore = stops;
    PresentUntilStarted(dev, frames, tookMs);
    snprintf(d, sizeof d, "device made again in %.0f ms; %d starts, %d stopped, available %d", againMs, starts.load(), stopsBefore, int(Sa12AaMethodAvailable(Fsr)));
    Check(starting && starts == 3 && stopsBefore == 1 && Sa12AaMethodAvailable(Fsr), "a device released while the module starts on it stops it first", d);
    Check(!calledTwiceAtOnce, "the module is called from one thread at a time");
    Sa12UseAaModuleFile(Fsr, L"g64fsr.dll");
}

// The game quits while NVIDIA's and AMD's own modules start. It does not release the device then: the process ends under the starting
// threads, whose vendor DLLs are still told that it does. A process of its own (sa12test exit <ms>): a device, frames for that long, the end.
constexpr DWORD ExitedInStart = 7, ExitedAfterStart = 8;
int ExitSession(int argc, char** argv)
{
    auto* mgr = static_cast<IShaderDeviceMgr*>(sa12::Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    if (argc < 3 || !mgr || mgr->Init() != INIT_OK) return 3;
    const HWND window = CreateWindowExW(0, L"STATIC", L"sa12test", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, nullptr, nullptr);
    ShaderDeviceInfo_t mode;
    mode.m_DisplayMode.m_nWidth = 640; mode.m_DisplayMode.m_nHeight = 480; mode.m_bWindowed = true; mode.m_nBackBufferCount = 1;
    if (!mgr->SetMode(window, 0, mode)) return 4;
    auto* dev = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
    LARGE_INTEGER made; QueryPerformanceCounter(&made);
    while (MsSince(made) < atof(argv[2])) { dev->Present(); Sleep(1); }
    ExitProcess(Sa12AaModuleStarting(aatest::Dlaa) || Sa12AaModuleStarting(aatest::Fsr) ? ExitedInStart : ExitedAfterStart);
}
void ExitTests()
{
    constexpr DWORD GiveUpMs = 30000;
    char exe[MAX_PATH], d[256] = "";
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    bool ended = true; int during = 0;
    for (int ms : { 0, 20, 100, 300, 1000, 2000 })
    {
        char command[MAX_PATH + 32]; snprintf(command, sizeof command, "\"%s\" exit %d", exe, ms);
        STARTUPINFOA start{}; start.cb = sizeof start;
        PROCESS_INFORMATION process{};
        if (!CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &process)) { ended = false; break; }
        DWORD code = 0;
        if (WaitForSingleObject(process.hProcess, GiveUpMs) != WAIT_OBJECT_0) { TerminateProcess(process.hProcess, 1); WaitForSingleObject(process.hProcess, INFINITE); }
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread); CloseHandle(process.hProcess);
        ended = ended && (code == ExitedInStart || code == ExitedAfterStart);
        during += code == ExitedInStart;
        snprintf(d + strlen(d), sizeof d - strlen(d), "%s%d ms: 0x%lX", *d ? ", " : "", ms, code);
    }
    // a build folder without the vendors' modules has nothing to start: only the process's end is tested there
    char* const name = strrchr(exe, '\\') + 1;
    bool present = false;
    for (const char* module : { "g64dlaa.dll", "g64fsr.dll" })
    {
        strcpy_s(name, size_t(exe + MAX_PATH - name), module);
        present = present || GetFileAttributesA(exe) != INVALID_FILE_ATTRIBUTES;
    }
    if (!present) printf("  the modules are not in this folder: a start under way at the process's end is not tested\n");
    Check(ended && (during > 0 || !present), "the process ends while the modules start, without a hang or a fault", d);
}
}  // namespace aastarttest

#pragma comment(linker, "/EXPORT:G64AaModule=TestAaModule")
extern "C" const G64AaModuleApi* TestAaModule() { return &aastarttest::Module; }
