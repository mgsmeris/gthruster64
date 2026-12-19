// materialsystem.dll, the recording shim: a replacement DLL with the stock DLL's exports. It loads the
// stock DLL under another name, serves the same CreateInterface names through proxies that record every
// call (msproxy.h) and writes the trace file (mstrace.h). It is installed only by the redirect loader
// (redirect.h) into a test folder; see docs/materialsystem-shim.md.
//
// Environment (read once, on the first CreateInterface call):
//   G64_MS_STOCK   path of the stock DLL; default: materialsystem_stock.dll beside this DLL
//   G64_MS_TRACE   path of the trace file; default: materialsystem-<process id>.gtrace beside this DLL
#include "msproxy.h"
#include <bcrypt.h>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

// The engine writes this cell (the tier1 ICvar pointer); the shim copies it to the stock DLL's own cell.
extern "C" __declspec(dllexport) void* cvar = nullptr;

namespace {

// The stock DLL this shim is written against: the KeyValues dump needs its layout and one of its cells.
constexpr char kKnownStockSha256[] = "2f26f00671e6706a85d1fc9ebf96c3c2c8e6ba80d8e3ccae5ba48781e4e6e788";
constexpr uintptr_t kKeyNameFnCellRva = 0xDE1B0;    // PTR_FUN_1800de1b0: the stock DLL's KeyValues::GetName function pointer
constexpr size_t kTraceBufferBytes = 1u << 20;

HMODULE g_module;
std::once_flag g_initOnce;
msc::Shim* g_shim;

std::wstring moduleDirectory() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(g_module, path, MAX_PATH);
    std::wstring dir(path, n);
    return dir.substr(0, dir.find_last_of(L"\\/") + 1);
}

std::string narrow(const std::wstring& w) {
    std::string s(size_t(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), int(s.size()), nullptr, nullptr);
    s.resize(s.empty() ? 0 : s.size() - 1);
    return s;
}

void logLine(const std::wstring& directory, const char* format, ...) {
    const std::wstring path = directory + L"materialsystem-shim.log";
    FILE* f = _wfopen(path.c_str(), L"a");
    if (!f) return;
    va_list args;
    va_start(args, format);
    vfprintf(f, format, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

std::wstring environmentPath(const wchar_t* name) {
    wchar_t value[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(name, value, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::wstring(value, n) : std::wstring();
}

bool readFile(const std::wstring& path, std::vector<unsigned char>& bytes) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    const bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (1ll << 31);
    if (ok) {
        bytes.resize(size_t(size.QuadPart));
        DWORD got = 0;
        CloseHandle(f);
        f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        const bool read = f != INVALID_HANDLE_VALUE && ReadFile(f, bytes.data(), DWORD(bytes.size()), &got, nullptr) && got == bytes.size();
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        return read;
    }
    CloseHandle(f);
    return false;
}

bool sha256Hex(const std::vector<unsigned char>& data, std::string& hex) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    unsigned char digest[32];
    const bool ok = BCryptHash(alg, nullptr, 0, const_cast<PUCHAR>(data.data()), ULONG(data.size()), digest, sizeof digest) >= 0;
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return false;
    hex.clear();
    for (unsigned char b : digest) {
        char two[3];
        snprintf(two, sizeof two, "%02x", b);
        hex += two;
    }
    return true;
}

bool isKnownStock(const std::wstring& path) {
    std::vector<unsigned char> bytes;
    std::string hex;
    return readFile(path, bytes) && sha256Hex(bytes, hex) && hex == kKnownStockSha256;
}

void initialise() {
    const std::wstring directory = moduleDirectory();
    std::wstring stockPath = environmentPath(L"G64_MS_STOCK");
    if (stockPath.empty()) stockPath = directory + L"materialsystem_stock.dll";
    std::wstring tracePath = environmentPath(L"G64_MS_TRACE");
    if (tracePath.empty()) tracePath = directory + L"materialsystem-" + std::to_wstring(GetCurrentProcessId()) + L".gtrace";

    const HMODULE stock = LoadLibraryExW(stockPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!stock) {
        logLine(directory, "cannot load the stock DLL %s (error %lu)", narrow(stockPath).c_str(), GetLastError());
        return;
    }
    const auto create = reinterpret_cast<msc::Shim::CreateFn>(GetProcAddress(stock, "CreateInterface"));
    void** stockCvar = reinterpret_cast<void**>(GetProcAddress(stock, "cvar"));
    if (!create || !stockCvar) {
        logLine(directory, "%s lacks CreateInterface or the cvar export", narrow(stockPath).c_str());
        return;
    }

    auto shim = std::make_unique<msc::Shim>(create, &cvar, stockCvar);
    if (!shim->rec.writer.openFile(narrow(tracePath).c_str(), conform::kMsMagic, kTraceBufferBytes)) {
        logLine(directory, "cannot write the trace %s", narrow(tracePath).c_str());
        return;
    }
    if (isKnownStock(stockPath))
        shim->rec.kvNameCell = reinterpret_cast<void* const*>(reinterpret_cast<uintptr_t>(stock) + kKeyNameFnCellRva);
    else
        logLine(directory, "%s is not the stock build the KeyValues dump is written for; KeyValues arguments are recorded as handles", narrow(stockPath).c_str());

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    msc::recordControl(&shim->rec, msc::CTL_START,
                       std::move(conform::Rec().i(frequency.QuadPart).i(msc::Recorder::now()).s(narrow(stockPath).c_str()).i(shim->rec.kvNameCell != nullptr)));
    logLine(directory, "recording %s to %s", narrow(stockPath).c_str(), narrow(tracePath).c_str());
    g_shim = shim.release();
}

} // namespace

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int* returnCode) {
    std::call_once(g_initOnce, initialise);
    if (!g_shim) {
        if (returnCode) *returnCode = 1;    // IFACE_FAILED
        return nullptr;
    }
    return g_shim->createInterface(name, returnCode);
}

extern "C" BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    } else if (reason == DLL_PROCESS_DETACH && g_shim) {
        msc::recordControl(&g_shim->rec, msc::CTL_STOP, conform::Rec());
        g_shim->rec.writer.flushIfIdle();
    }
    return TRUE;
}
