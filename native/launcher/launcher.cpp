// gThruster64 launcher (gthruster64-launcher.exe). Steam starts it through Garry's Mod's launch
// option, "<launcher>" %command%, so a normal Play in Steam runs it. It:
//   1. checks gThruster64's files against manifest.txt and repairs them from pristine\;
//   2. compares the game binaries with the builds this release was tested on (an unknown build,
//      e.g. after a GMod update, starts the module in safe mode: every feature off);
//   3. shows its window for 3 seconds (Settings pauses the countdown) and asks: before installing a
//      newer release, and before downloading the files of AMD and NVIDIA that are not in the release;
//   4. starts the game with the module loaded before game code runs, starts the overlay
//      (gthruster64.exe companion, unless launcher.cfg has overlay=0), and waits for the game to
//      exit so that Steam sees the game running.
// Also: --install (from an unpacked release), --install-to <game folder> [folder with the makers' files ...],
// --uninstall, --record-build <name> (development).
#include "launcher_dependencies.h"
#include "launcher_http.h"
#include <commctrl.h>
#include <dxgi.h>
#include <netlistmgr.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <algorithm>
#include <thread>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "wintrust.lib")

using namespace gtl;

static std::wstring g_root;          // the launcher's folder

static std::wstring SelfPath()
{
    std::wstring self(MAX_PATH, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), MAX_PATH));
    return self;
}
static FILE* g_log = nullptr;
static const wchar_t* const kTool = L"gthruster64.exe";         // overlay, benchmarks and profile reports
static const wchar_t* const kTitle = L"gThruster64";

static void Log(const char* fmt, ...)
{
    if (!g_log) _wfopen_s(&g_log, Join(g_root, L"launcher.log").c_str(), L"a");
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "%04d-%02d-%02d %02d:%02d:%02d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

static std::string Config(const char* key)
{
    std::string text;
    if (!ReadAll(Join(g_root, L"launcher.cfg"), text)) return {};
    std::string v;
    size_t n = strlen(key);
    for (auto& l : Lines(text)) if (!l.compare(0, n, key) && l.size() > n && l[n] == '=') v = l.substr(n + 1);
    return v;
}
static std::string Version()
{
    std::string v;
    ReadAll(Join(g_root, L"version.txt"), v);
    auto l = Lines(v);
    return l.empty() ? "0" : l[0];
}

static bool ProcessRunning(const wchar_t* name)
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{ sizeof e };
    bool found = false;
    for (BOOL ok = Process32FirstW(s, &e); ok && !found; ok = Process32NextW(s, &e)) found = _wcsicmp(e.szExeFile, name) == 0;
    CloseHandle(s);
    return found;
}

// The process that started this one, for the log: a start the user did not ask for can be traced to its cause.
static std::string ParentProcess()
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return "unknown";
    std::map<DWORD, PROCESSENTRY32W> running;
    PROCESSENTRY32W e{ sizeof e };
    for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) running[e.th32ProcessID] = e;
    CloseHandle(s);
    const DWORD parent = running[GetCurrentProcessId()].th32ParentProcessID;
    const auto it = running.find(parent);
    return std::to_string(parent) + " (" + (it == running.end() ? "ended" : Narrow(it->second.szExeFile)) + ")";
}

static void ToClipboard(const std::wstring& s)
{
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t)))
    {
        memcpy(GlobalLock(g), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(g);
        if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
    }
    CloseClipboard();
}

// ---------------------------------------------------------------- Steam

static std::wstring SteamDir()
{
    wchar_t buf[MAX_PATH] = {}; DWORD n = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS)
    {
        std::wstring s = buf;
        for (auto& c : s) if (c == L'/') c = L'\\';
        return s;
    }
    return L"C:\\Program Files (x86)\\Steam";
}

// Garry's Mod's folder from Steam's library folders.
static std::wstring FindGameDir()
{
    std::vector<std::wstring> roots{ SteamDir() };
    std::string vdf;
    if (ReadAll(Join(roots[0], L"steamapps\\libraryfolders.vdf"), vdf))
        for (auto& t : VdfTokens(vdf))
            if (t.kind == 0 && t.text.size() > 2 && t.text[1] == ':') roots.push_back(Widen(t.text));
    for (auto& r : roots)
    {
        std::wstring d = Join(r, L"steamapps\\common\\GarrysMod");
        if (Exists(Join(d, L"gmod_win64.exe"))) return d;
    }
    return {};
}

// Every Steam account's localconfig.vdf on this computer.
static std::vector<std::wstring> LocalConfigs()
{
    std::vector<std::wstring> out;
    std::wstring ud = Join(SteamDir(), L"userdata");
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(Join(ud, L"*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return out;
    do
    {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || f.cFileName[0] == L'.') continue;
        std::wstring c = Join(ud, std::wstring(f.cFileName) + L"\\config\\localconfig.vdf");
        if (Exists(c)) out.push_back(c);
    } while (FindNextFileW(h, &f));
    FindClose(h);
    return out;
}

struct LaunchOptionEdit { int changed = 0, already = 0; };      // Steam accounts

// Sets (or, with remove, takes out) the launcher in Garry's Mod's launch option for every
// account. Steam must be closed: it rewrites localconfig.vdf when it exits. Each file is backed
// up next to itself first. `already` counts the accounts whose option needed no change.
static LaunchOptionEdit EditLaunchOptions(const std::wstring& launcher, bool remove)
{
    LaunchOptionEdit result;
    for (auto& file : LocalConfigs())
    {
        std::string text;
        if (!ReadAll(file, text)) { Log("launch option: %s could not be read", Narrow(file).c_str()); continue; }
        std::string cur;
        std::string probe = text;
        bool hasApp = VdfAppLaunchOptions(probe, "4000", &cur, nullptr);
        std::wstring now = Widen(cur);
        std::wstring want = remove ? RemoveLaunchOption(now) : ComposeLaunchOption(now, launcher);
        if (want == now && hasApp) { result.already++; continue; }
        if (remove && !hasApp) continue;
        std::string w = Narrow(want);
        if (!VdfAppLaunchOptions(text, "4000", nullptr, &w)) { Log("launch option: no apps block in %s", Narrow(file).c_str()); continue; }
        CopyFileW(file.c_str(), (file + L".gthruster64-backup").c_str(), FALSE);
        if (WriteAll(file, text)) { result.changed++; Log("launch option %s in %s", remove ? "removed" : "set", Narrow(file).c_str()); }
        else Log("launch option: %s could not be written", Narrow(file).c_str());
    }
    return result;
}

// Whether any account's launch option for Garry's Mod still starts the launcher.
static bool LaunchOptionNamesLauncher()
{
    for (auto& file : LocalConfigs())
    {
        std::string text, option;
        if (!ReadAll(file, text) || !VdfAppLaunchOptions(text, "4000", &option, nullptr)) continue;
        const std::wstring now = Widen(option);
        if (WithoutLauncher(now) != now) return true;
    }
    return false;
}

// ---------------------------------------------------------------- starting the game

// LoadLibraryW(module) on a new thread in the suspended game; true when it returned a module.
static bool LoadModule(HANDLE process, const std::wstring& module)
{
    const size_t bytes = (module.size() + 1) * sizeof(wchar_t);
    void* path = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!path) return false;
    bool loaded = false;
    auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    if (WriteProcessMemory(process, path, module.c_str(), bytes, nullptr))
        if (HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, path, 0, nullptr))
        {
            // In a process started suspended this thread also runs the loader's process initialisation (the exe's
            // imports) before LoadLibraryW, which a cold disk or a virus scanner can stretch. It reads `path` and has to
            // finish before the game's own code runs, so it is waited for as long as the process lives.
            const HANDLE ends[] = { process, thread };
            const DWORD threadEnded = WAIT_OBJECT_0 + 1;
            DWORD ended = WaitForMultipleObjects(2, ends, FALSE, 30000);
            if (ended == WAIT_TIMEOUT)
            {
                Log("the module is still loading after 30 s; waiting for it");
                ended = WaitForMultipleObjects(2, ends, FALSE, INFINITE);
            }
            DWORD code = 0;                                  // the low 32 bits of the module's address
            loaded = ended == threadEnded && GetExitCodeThread(thread, &code) && code != 0;
            CloseHandle(thread);
        }
    VirtualFreeEx(process, path, 0, MEM_RELEASE);
    return loaded;
}

// Starts the game suspended, loads the module into it before any game code runs, then lets it
// run (the start-up order lua_vm=1 needs). Returns the process, or null.
static HANDLE StartGame(const std::wstring& exe, const std::vector<std::wstring>& args, const std::wstring& module, bool& loaded)
{
    loaded = false;
    std::wstring cmd = CommandLine(exe, args);
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    DWORD flags = module.empty() ? 0 : CREATE_SUSPENDED;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, DirOf(exe).c_str(), &si, &pi))
    {
        Log("CreateProcess %s failed (%lu)", Narrow(exe).c_str(), GetLastError());
        return nullptr;
    }
    if (!module.empty())
    {
        loaded = LoadModule(pi.hProcess, module);
        Log(loaded ? "module loaded before game start" : "module did not load; the game runs without it");
        ResumeThread(pi.hThread);
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// The overlay for this game process: gthruster64.exe companion, without a console window and
// with the launcher's own (normal) rights; it exits with the game, so it is not waited for.
static void StartCompanion(DWORD pid)
{
    const bool overlay = OverlayEnabled(ReadOptions(Join(g_root, L"launcher.cfg")));
    bool sessions = false;
    for (auto& o : ReadOptions(Join(g_root, L"gthruster-options.txt"))) sessions |= o.key == "session_recording" && o.on;
    if (!overlay && !sessions) return;
    std::wstring tool = Join(g_root, kTool);
    if (!Exists(tool)) { Log("overlay: %s not found", Narrow(tool).c_str()); return; }
    std::wstring cmd = CompanionCommand(tool, pid, overlay);
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tool.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi))
    {
        Log("overlay: CreateProcess failed (%lu)", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Log(overlay ? "overlay started" : "session reports: written when the game ends");
}

// ---------------------------------------------------------------- updates

// A short text, such as GitHub's answer about the newest release.
static bool HttpsGetText(const std::wstring& url, std::string& body, std::wstring& why)
{
    constexpr size_t largest = 4 << 20;
    body.clear();
    return HttpsGet(url, L"Accept: application/vnd.github+json\r\n", [&](const void* bytes, size_t count)
    {
        if (count > largest - body.size()) { why = L"the answer is too long"; return false; }
        body.append(static_cast<const char*>(bytes), count);
        return true;
    }, why);
}
static bool FetchFile(const std::wstring& url, const ByteSink& sink, std::wstring& why) { return HttpsGet(url, nullptr, sink, why); }

static std::string JsonString(const std::string& json, const std::string& key, size_t from = 0, size_t* at = nullptr)
{
    size_t k = json.find("\"" + key + "\"", from);
    if (k == std::string::npos) return {};
    size_t q = json.find('"', json.find(':', k) + 1);
    if (q == std::string::npos) return {};
    std::string v;
    size_t i = q + 1;
    for (; i < json.size() && json[i] != '"'; i++) { if (json[i] == '\\' && i + 1 < json.size()) i++; v += json[i]; }
    if (at) *at = i;
    return v;
}

struct Release { std::string version, zipUrl; };

// The newest release on GitHub (launcher.cfg: update_repo=owner/name). Nothing is installed here.
static Release LatestRelease()
{
    Release rel;
    std::string repo = Config("update_repo");
    if (repo.empty() || Config("update_check") == "0") return rel;
    std::string body;
    std::wstring why;
    if (!HttpsGetText(L"https://api.github.com/repos/" + Widen(repo) + L"/releases/latest", body, why)) return rel;
    rel.version = JsonString(body, "tag_name");
    for (size_t at = 0;;)
    {
        std::string url = JsonString(body, "browser_download_url", at, &at);
        if (url.empty()) break;
        if (url.size() > 4 && !_stricmp(url.c_str() + url.size() - 4, ".zip")) { rel.zipUrl = url; break; }
    }
    if (rel.zipUrl.empty()) rel.version.clear();
    return rel;
}

// Downloads and installs a release the user agreed to. The release zip is unpacked with
// Windows' own tar.exe and checked against its manifest before anything is replaced.
static bool ApplyUpdate(const Release& rel, std::wstring& why)
{
    std::wstring dir = Join(g_root, L"update"), zip = Join(dir, L"release.zip"), out = Join(dir, L"release");
    MakeDirs(out);
    constexpr uint64_t largestRelease = 512ull << 20;
    if (!DownloadToFile(Widen(rel.zipUrl), zip, largestRelease, FetchFile, why)) { why = L"the download failed: " + why; return false; }
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = Join(sys, L"tar.exe");
    std::wstring cmd = QuoteArg(tar) + L" -xf " + QuoteArg(zip) + L" -C " + QuoteArg(out);
    STARTUPINFOW si{ sizeof si }; PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) { why = L"tar.exe not started"; return false; }
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    DeleteFileW(zip.c_str());
    if (code != 0) { why = L"the release zip could not be unpacked"; return false; }
    std::wstring package = Exists(Join(out, L"manifest.txt")) ? out : Join(out, L"gthruster64");
    return InstallRelease(package, g_root, {}, why);
}

// ---------------------------------------------------------------- the files of AMD and NVIDIA

// What the start found out about them. `listId` names the list (DependencyListId).
struct DependencyCheck
{
    std::vector<DependencyStatus> usable;
    std::string listId;
    bool unlistedFileStays = false;     // a file other than the listed one is in bin\win64 and could not be renamed
};

static bool HasNvidiaCard()
{
    constexpr UINT nvidia = 0x10DE;
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) == S_OK; i++)
    {
        DXGI_ADAPTER_DESC1 card{};
        if (SUCCEEDED(adapter->GetDesc1(&card)) && card.VendorId == nvidia) return true;
    }
    return false;
}

// Whether Windows has an internet connection. It asks the network service, so not on the window's thread; sends nothing.
static bool IsOnline()
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return false;
    VARIANT_BOOL online = VARIANT_FALSE;
    {
        Microsoft::WRL::ComPtr<INetworkListManager> networks;
        if (SUCCEEDED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&networks)))) networks->get_IsConnectedToInternet(&online);
    }
    CoUninitialize();
    return online != VARIANT_FALSE;
}

// Compares the files in bin\win64 with the list. A missing one is taken from the pristine copies of an older release, which
// shipped it; one that is not the listed file is set aside, so that the game cannot load it.
static DependencyCheck CheckDependencyFiles()
{
    DependencyCheck check;
    const auto list = ReadDependencies(Join(g_root, kDependencyList));
    if (list.empty()) { Log("%s is missing or names no file: the files of AMD and NVIDIA are not checked", Narrow(kDependencyList).c_str()); return check; }
    BuildHashes hashes(Join(g_root, L"dependencyhash-cache.txt"));
    auto files = CheckDependencies(g_root, list, hashes);
    for (auto& name : PlaceLocalDependencies(g_root, DependenciesToOffer(files), { Join(Join(g_root, L"pristine"), kDependencyFolder) }))
    {
        Log("%s: taken from the pristine copies", Narrow(name).c_str());
        for (auto& f : files) if (f.file.file == name) f.state = DependencyState::Ready;
    }
    for (auto& f : files) if (f.state == DependencyState::Different) Log("%s is not the listed version %s: not used", Narrow(f.file.file).c_str(), f.file.version.c_str());
    check.unlistedFileStays = !SetAsideUnlistedFiles(g_root, files);
    if (check.unlistedFileStays) Log("a file that is not the listed one could not be renamed");
    DeleteDependencyLeftovers(g_root, files);
    bool nvidiaFileMissing = false;
    for (auto& f : files) nvidiaFileMissing |= f.file.nvidiaOnly && f.state != DependencyState::Ready;
    check.usable = UsableDependencies(g_root, files, !nvidiaFileMissing || HasNvidiaCard());
    check.listId = DependencyListId(g_root);
    return check;
}

// ---------------------------------------------------------------- window

enum { IdStart = 101, IdSettings, IdWithout, IdInstall, IdLater, IdSave, IdCancel, IdDefaults, IdOverlay, IdFiles, IdDownload, IdNoDownload, IdStopDownload,
       IdLicense = 150, IdOption = 200 };
static const UINT WmRelease = WM_APP + 1, WmOnline = WM_APP + 2;
static const int Width = 640;
static const int ProgressSteps = 1000;

// What the window shows. Files: the question about the files of AMD and NVIDIA.
enum class Screen { Countdown, Update, Files, Downloading, Settings };

struct Ui
{
    HWND wnd = nullptr, text = nullptr, status = nullptr, start = nullptr, settings = nullptr, without = nullptr, install = nullptr, later = nullptr;
    HWND save = nullptr, cancel = nullptr, defaults = nullptr;
    std::vector<HWND> checks, notes, headers;
    std::vector<Option> states;      // the Settings screen's checkboxes as it opened, Features() order
    bool recommended = false;        // Use recommended was pressed: Save writes every checkbox
    HWND overlay = nullptr, overlayNote = nullptr, overlayHeader = nullptr;
    bool overlayOn = true;           // launcher.cfg overlay
    HFONT font = nullptr, bold = nullptr;
    DWORD deadline = 0;              // tick count when the game starts; counts on the countdown's screen only
    bool settingsOpen = false, asking = false;
    int result = 0;                  // 1 start with gThruster64, 2 start without, 3 install the update
    Release release;
    std::wstring statusLine;
    DependencyCheck files;
    std::vector<Dependency> offers;  // of files.usable, those not in place
    bool askFiles = false;           // the question about them is open, after the start found them missing
    bool filesOpen = false;          // the same question, opened from Settings
    std::shared_ptr<DownloadRun> download, stopping;     // the one on the screen; one that was cancelled and has not ended yet
    HWND filesHeader = nullptr, filesButton = nullptr, filesNote = nullptr;      // on the Settings screen
    HWND offerText = nullptr, accept = nullptr, decline = nullptr, stop = nullptr, progress = nullptr;
    std::vector<HWND> offerRows;     // three for each offer: name, size, maker and version
    std::vector<HWND> licenses;      // a button for each of licenseUrls
    std::vector<std::wstring> licenseUrls;
};
static Ui g_ui;

static Screen CurrentScreen()
{
    const Ui& u = g_ui;
    if (u.download) return Screen::Downloading;
    if (u.settingsOpen) return u.filesOpen ? Screen::Files : Screen::Settings;
    if (u.asking) return Screen::Update;
    return u.askFiles ? Screen::Files : Screen::Countdown;
}

static HWND Control(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, HFONT font = nullptr)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_ui.wnd, HMENU(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, WPARAM(font ? font : g_ui.font), TRUE);
    return c;
}

static const wchar_t* GroupTitle(Group g)
{
    switch (g)
    {
    case Group::Lua: return L"Lua (lua_shared.dll)";
    case Group::Engine: return L"Engine (engine.dll)";
    case Group::Files: return L"Files (filesystem_stdio.dll, datacache.dll)";
    case Group::Materials: return L"Materials and textures (materialsystem.dll)";
    case Group::Renderer: return L"DirectX 12 (shaderapidx9.dll)";
    case Group::Models: return L"Models (studiorender.dll)";
    case Group::Game: return L"Game (client.dll, vphysics.dll)";
    case Group::Reports: return L"Log reports";
    }
    return L"";
}

static void Place(HWND control, int x, int y, int w, int h) { SetWindowPos(control, nullptr, x, y, w, h, SWP_NOZORDER); }

// The rows of Settings that are not switches of the module: the overlay and the files of AMD and NVIDIA. Returns the end.
static int PlaceLauncherRows(int y)
{
    const Ui& u = g_ui;
    Place(u.overlayHeader, 16, y + 8, Width - 32, 20);
    Place(u.overlay, 24, y + 30, 230, 22);
    Place(u.overlayNote, 260, y + 33, Width - 276, 20);
    y += 54;
    if (u.files.usable.empty()) return y;
    Place(u.filesHeader, 16, y + 8, Width - 32, 20);
    Place(u.filesButton, 24, y + 30, 150, 26);
    Place(u.filesNote, 260, y + 35, Width - 276, 20);
    return y + 60;
}

// The list of the question about the files, and the makers' licenses below it. Returns the end.
static int PlaceOffer()
{
    const Ui& u = g_ui;
    Place(u.offerText, 16, 64, Width - 32, 60);
    int y = 132;
    for (size_t i = 0; i + 2 < u.offerRows.size(); i += 3)
    {
        Place(u.offerRows[i], 24, y, 290, 20);
        Place(u.offerRows[i + 1], 320, y, 80, 20);
        Place(u.offerRows[i + 2], 410, y, Width - 426, 20);
        y += 20;
    }
    y += 8;
    for (size_t i = 0; i < u.licenses.size(); i++) Place(u.licenses[i], 16 + 160 * int(i), y, 150, 26);
    return y + 42;
}

// Places the controls of the current screen and hides the others.
static void Layout()
{
    Ui& u = g_ui;
    const Screen screenNow = CurrentScreen();
    const bool s = screenNow == Screen::Settings, countdown = screenNow == Screen::Countdown, update = screenNow == Screen::Update;
    const bool offer = screenNow == Screen::Files, loading = screenNow == Screen::Downloading, launcherFiles = s && !u.files.usable.empty();
    int y = 108, columns = 1;
    if (s)
    {
        // Rows closer together where the list would not fit on the screen; still too tall, the groups from the middle of the
        // list on go to a second column on the right.
        RECT area{}; SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
        const int screen = area.bottom - area.top;
        const int filesRow = u.files.usable.empty() ? 0 : 60;
        const int rows = int(Features().size()) + 1, rest = 108 + 30 * (int(u.headers.size()) + 1) + filesRow + 10 + 44 + 40;
        const int pitch = rows * 24 + rest <= screen ? 24 : 20;
        columns = rows * pitch + rest <= screen ? 1 : 2;
        size_t row = 0, header = 0;
        int x = 0, bottom = y;
        for (size_t i = 0; i < Features().size(); i++)
        {
            if (i == 0 || Features()[i].group != Features()[i - 1].group)
            {
                if (columns == 2 && x == 0 && i >= Features().size() / 2)
                {
                    // the launcher's own rows close the left column
                    bottom = PlaceLauncherRows(y);
                    x = Width;
                    y = 108;
                }
                else y += i ? 8 : 0;
                SetWindowPos(u.headers[header++], nullptr, x + 16, y, Width - 32, 20, SWP_NOZORDER);
                y += 22;
            }
            SetWindowPos(u.checks[row], nullptr, x + 24, y, 230, pitch - 2, SWP_NOZORDER);
            SetWindowPos(u.notes[row], nullptr, x + 260, y + 3, Width - 276, pitch - 4, SWP_NOZORDER);
            row++;
            y += pitch;
        }
        if (columns == 1) y = PlaceLauncherRows(y);
        y = (y > bottom ? y : bottom) + 10;
    }
    if (offer) y = PlaceOffer();
    const auto show = [](bool shown, std::initializer_list<HWND> controls) { for (HWND h : controls) ShowWindow(h, shown ? SW_SHOW : SW_HIDE); };
    for (HWND h : u.checks) show(s, { h });
    for (HWND h : u.notes) show(s, { h });
    for (HWND h : u.headers) show(s, { h });
    for (HWND h : u.offerRows) show(offer, { h });
    for (HWND h : u.licenses) show(offer, { h });
    show(s, { u.overlay, u.overlayNote, u.overlayHeader, u.save, u.cancel, u.defaults });
    show(launcherFiles, { u.filesHeader, u.filesButton, u.filesNote });
    show(countdown, { u.start, u.settings, u.without });
    show(update, { u.install, u.later });
    show(offer, { u.offerText, u.accept, u.decline });
    show(loading, { u.progress, u.stop });
    show(!offer && !loading, { u.status });
    for (HWND h : { u.start, u.install, u.save, u.accept, u.stop }) Place(h, 16, y, 150, 28);
    for (HWND h : { u.settings, u.later, u.cancel, u.decline }) Place(h, 176, y, 150, 28);
    Place(u.without, 336, y, 200, 28);
    Place(u.defaults, 336, y, 150, 28);
    Place(u.progress, 16, 70, Width - 32, 18);
    RECT r{ 0, 0, Width * columns, y + 44 };
    AdjustWindowRectEx(&r, WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOPMOST);
    SetWindowPos(u.wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
}

// Settings is much taller than the countdown, and on a small screen twice as wide: moves the window up and left
// where it would run off the screen.
static void KeepOnScreen()
{
    RECT area{}, r{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0) || !GetWindowRect(g_ui.wnd, &r)) return;
    if (r.bottom <= area.bottom && r.right <= area.right) return;
    LONG top = r.bottom <= area.bottom ? r.top : area.bottom - (r.bottom - r.top);
    LONG left = r.right <= area.right ? r.left : area.right - (r.right - r.left);
    SetWindowPos(g_ui.wnd, nullptr, left > area.left ? left : area.left, top > area.top ? top : area.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

static void ShowStates(const std::vector<Option>& st)
{
    for (size_t i = 0; i < g_ui.checks.size(); i++) SendMessageW(g_ui.checks[i], BM_SETCHECK, st[i].on ? BST_CHECKED : BST_UNCHECKED, 0);
}

static bool DirectX12On()
{
    for (auto& o : ReadOptions(Join(g_root, L"gthruster-options.txt"))) if (o.key == "shaderapi_d3d12" && o.on) return true;
    return false;
}

// The rows, license buttons and texts about the files, made again when the set of files to offer changed.
static void UpdateOffer()
{
    Ui& u = g_ui;
    u.offers = DependenciesToOffer(u.files.usable);
    for (HWND h : u.offerRows) DestroyWindow(h);
    for (HWND h : u.licenses) DestroyWindow(h);
    u.offerRows.clear(); u.licenses.clear(); u.licenseUrls.clear();
    for (auto& d : u.offers)
    {
        u.offerRows.push_back(Control(L"STATIC", d.file.c_str(), 0, 0, 0, 10, 10, 0));
        u.offerRows.push_back(Control(L"STATIC", Megabytes(d.size).c_str(), SS_RIGHT, 0, 0, 10, 10, 0));
        u.offerRows.push_back(Control(L"STATIC", (d.maker + L", version " + Widen(d.version)).c_str(), 0, 0, 0, 10, 10, 0));
        if (std::find(u.licenseUrls.begin(), u.licenseUrls.end(), d.license) != u.licenseUrls.end()) continue;
        u.licenses.push_back(Control(L"BUTTON", (d.maker + L" license").c_str(), WS_TABSTOP, 0, 0, 10, 10, IdLicense + int(u.licenses.size())));
        u.licenseUrls.push_back(d.license);
    }
    SetWindowTextW(u.accept, (L"Download (" + Megabytes(TotalSize(u.offers)) + L")").c_str());
    SetWindowTextW(u.filesNote, DependencySummary(u.files.usable).c_str());
    EnableWindow(u.filesButton, !u.offers.empty());
}
static const wchar_t* const kOfferText = L"They come from the makers' own GitHub pages, and each file is checked before it is used. Downloading them means that you "
                                         L"accept the makers' licenses. They are for the DirectX 12 mode: without them the game starts as usual, but does not offer these options.";

// The user said yes: the files arrive on a thread of their own. It touches only the run, which it keeps alive, since the
// window can be closed before a stalled connection ends.
static void StartDownload()
{
    Ui& u = g_ui;
    auto run = std::make_shared<DownloadRun>();
    run->files = DependenciesToDownload(u.offers, UserAnswer::Yes);
    u.download = run;
    Log("downloading %zu file(s) of AMD and NVIDIA, %llu bytes", run->files.size(), static_cast<unsigned long long>(TotalSize(run->files)));
    std::thread([run, root = g_root] { RunDownload(root, *run, FetchFile, HasSignatureOf); }).detach();
}
// A run that has ended: what it put in place is no longer offered.
static void TakeDownloaded(const DownloadRun& run)
{
    Ui& u = g_ui;
    for (auto& name : run.placed)
    {
        Log("downloaded %s", Narrow(name).c_str());
        for (auto& f : u.files.usable) if (f.file.file == name) f.state = DependencyState::Ready;
    }
    if (!run.why.empty()) Log("download stopped: %s", Narrow(run.why).c_str());
    UpdateOffer();
    if (u.offers.empty()) u.askFiles = u.filesOpen = false;
}

// After a change of what the window shows. The countdown starts over when its screen comes back, and waits on the others.
static void ShowScreen()
{
    if (CurrentScreen() == Screen::Countdown) g_ui.deadline = GetTickCount() + 3000;
    Layout();
    KeepOnScreen();
}

static void CheckDownloads()
{
    Ui& u = g_ui;
    if (u.stopping && u.stopping->finished.load(std::memory_order_acquire))
    {
        TakeDownloaded(*std::exchange(u.stopping, nullptr));
        EnableWindow(u.accept, TRUE);
        ShowScreen();
    }
    if (u.download && u.download->finished.load(std::memory_order_acquire))
    {
        const auto run = std::exchange(u.download, nullptr);
        TakeDownloaded(*run);
        SetWindowTextW(u.offerText, (L"The download stopped. " + run->why + L".\nFiles that were complete are kept. Without the others the game starts as usual.").c_str());
        if (u.offers.empty()) SetWindowTextW(u.status, (L"Download complete. " + u.statusLine).c_str());
        ShowScreen();
    }
}
static std::wstring DownloadProgress(const DownloadRun& run)
{
    const size_t current = run.current;
    const uint64_t received = run.received;
    uint64_t end = 0;       // of the current file, counted from the first
    for (size_t i = 0; i <= current; i++) end += run.files[i].size;
    SendMessageW(g_ui.progress, PBM_SETPOS, WPARAM(received * ProgressSteps / TotalSize(run.files)), 0);
    if (received >= end) return L"Checking " + run.files[current].file;
    return L"Downloading " + run.files[current].file + L" (" + Megabytes(received) + L" of " + Megabytes(TotalSize(run.files)) + L")";
}

static void Tick()
{
    Ui& u = g_ui;
    CheckDownloads();
    std::wstring line;
    switch (CurrentScreen())
    {
    case Screen::Settings: line = L"Settings (the countdown waits). Changes apply when the game starts."; break;
    case Screen::Update: line = L"gThruster64 " + Widen(u.release.version) + L" is available (you have " + Widen(Version()) + L"). Install it now?"; break;
    case Screen::Files: line = DependencyQuestion(u.offers); break;
    case Screen::Downloading: line = DownloadProgress(*u.download); break;
    case Screen::Countdown:
        const int left = int(u.deadline - GetTickCount());
        if (left <= 0) { u.result = 1; DestroyWindow(u.wnd); return; }
        line = L"Starting Garry's Mod in " + std::to_wstring((left + 999) / 1000) + L" s";
        break;
    }
    SetWindowTextW(u.text, line.c_str());
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    Ui& u = g_ui;
    switch (m)
    {
    case WM_TIMER: Tick(); return 0;
    case WmRelease:
        if (!u.release.version.empty()) { u.asking = true; ShowScreen(); Tick(); }   // always ask; nothing installs on its own
        return 0;
    case WmOnline:
        if (ShouldAskForDependencies(u.offers, u.files.listId, Config("files_declined"), w != FALSE, DirectX12On()) && !u.download)
        {
            u.askFiles = true;
            if (!u.settingsOpen) { ShowScreen(); Tick(); }
        }
        return 0;
    case WM_COMMAND:
        // a press that arrives after its button was hidden (an accessibility tool, a slow machine) belongs to a screen that is gone
        if (l && !IsWindowVisible(HWND(l))) return 0;
        if (const size_t license = size_t(LOWORD(w)) - IdLicense; license < u.licenseUrls.size())
        {
            ShellExecuteW(h, L"open", u.licenseUrls[license].c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        switch (LOWORD(w))
        {
        case IdStart: u.result = 1; DestroyWindow(h); return 0;
        case IdWithout: u.result = 2; DestroyWindow(h); return 0;
        case IdSettings: u.settingsOpen = true; ShowScreen(); Tick(); return 0;
        case IdDefaults: u.recommended = true; ShowStates(RecommendedStates()); SendMessageW(u.overlay, BM_SETCHECK, BST_CHECKED, 0); return 0;
        case IdSave:
        {
            std::vector<Option> screen = u.states;
            for (size_t i = 0; i < u.checks.size(); i++) screen[i].on = SendMessageW(u.checks[i], BM_GETCHECK, 0, 0) == BST_CHECKED;
            WriteOptions(Join(g_root, L"gthruster-options.txt"), u.recommended ? SettingsToSave(screen) : SettingsToSave(screen, u.states));
            u.states = std::move(screen);
            u.overlayOn = SendMessageW(u.overlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
            WriteOptions(Join(g_root, L"launcher.cfg"), { { "overlay", u.overlayOn } });
            Log("settings saved");
        }
            [[fallthrough]];
        case IdCancel:
            u.recommended = false;
            ShowStates(u.states);
            SendMessageW(u.overlay, BM_SETCHECK, u.overlayOn ? BST_CHECKED : BST_UNCHECKED, 0);
            u.settingsOpen = false; ShowScreen(); Tick(); return 0;
        case IdInstall: u.result = 3; DestroyWindow(h); return 0;
        case IdLater: u.asking = false; Log("update %s declined", u.release.version.c_str()); ShowScreen(); Tick(); return 0;
        case IdFiles:
            SetWindowTextW(u.offerText, kOfferText);
            u.filesOpen = true; ShowScreen(); Tick(); return 0;
        case IdDownload: StartDownload(); ShowScreen(); Tick(); return 0;
        case IdNoDownload:
            WriteOptionValue(Join(g_root, L"launcher.cfg"), "files_declined", u.files.listId);
            Log("the files of AMD and NVIDIA were declined");
            u.askFiles = u.filesOpen = false; ShowScreen(); Tick(); return 0;
        case IdStopDownload:
            // the thread ends with its next bytes, or when its wait for them does; until then there is no second run
            u.download->cancel = true;
            u.stopping = std::move(u.download);
            EnableWindow(u.accept, FALSE);
            SetWindowTextW(u.offerText, L"The download was cancelled. Files that were complete are kept. Without the others the game starts as usual.");
            ShowScreen(); Tick(); return 0;
        }
        break;
    case WM_CTLCOLORSTATIC:
        // the description column in grey
        if (HWND(l) == u.overlayNote || HWND(l) == u.filesNote) { SetTextColor(HDC(w), GetSysColor(COLOR_GRAYTEXT)); SetBkMode(HDC(w), TRANSPARENT); return LRESULT(GetSysColorBrush(COLOR_BTNFACE)); }
        for (HWND n : u.notes) if (HWND(l) == n) { SetTextColor(HDC(w), GetSysColor(COLOR_GRAYTEXT)); SetBkMode(HDC(w), TRANSPARENT); return LRESULT(GetSysColorBrush(COLOR_BTNFACE)); }
        break;
    case WM_CLOSE: u.result = 2; DestroyWindow(h); return 0;     // closing the window still starts the game, without us
    case WM_DESTROY:
        if (u.download) u.download->cancel = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// The 3-second window. Returns 1 start with gThruster64, 2 start without, 3 install the update.
static int ShowLauncher(const std::wstring& statusLine, const DependencyCheck& files)
{
    Ui& u = g_ui;
    u.statusLine = statusLine;
    u.files = files;
    const INITCOMMONCONTROLSEX bar{ sizeof bar, ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&bar);
    NONCLIENTMETRICSW nm{ sizeof nm };
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
    u.font = CreateFontIndirectW(&nm.lfMessageFont);
    LOGFONTW bf = nm.lfMessageFont; bf.lfWeight = FW_BOLD;
    u.bold = CreateFontIndirectW(&bf);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"gThruster64Launcher";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = HBRUSH(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);
    u.wnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, kTitle, WS_CAPTION | WS_SYSMENU, CW_USEDEFAULT, CW_USEDEFAULT, Width, 200, nullptr, nullptr, wc.hInstance, nullptr);
    Control(L"STATIC", (L"gThruster64 " + Widen(Version())).c_str(), 0, 16, 12, Width - 32, 20, 0, u.bold);
    u.text = Control(L"STATIC", L"", 0, 16, 40, Width - 32, 20, 0);
    u.status = Control(L"STATIC", statusLine.c_str(), 0, 16, 64, Width - 32, 40, 0);
    u.start = Control(L"BUTTON", L"Start now", BS_DEFPUSHBUTTON, 0, 0, 10, 10, IdStart);
    u.settings = Control(L"BUTTON", L"Settings", 0, 0, 0, 10, 10, IdSettings);
    u.without = Control(L"BUTTON", L"Start without gThruster64", 0, 0, 0, 10, 10, IdWithout);
    u.install = Control(L"BUTTON", L"Install update", BS_DEFPUSHBUTTON, 0, 0, 10, 10, IdInstall);
    u.later = Control(L"BUTTON", L"Not now", 0, 0, 0, 10, 10, IdLater);
    u.save = Control(L"BUTTON", L"Save", BS_DEFPUSHBUTTON, 0, 0, 10, 10, IdSave);
    u.cancel = Control(L"BUTTON", L"Cancel", 0, 0, 0, 10, 10, IdCancel);
    u.defaults = Control(L"BUTTON", L"Use recommended", 0, 0, 0, 10, 10, IdDefaults);
    u.states = FeatureStates(ReadOptions(Join(g_root, L"gthruster-options.txt")));
    for (size_t i = 0; i < Features().size(); i++)
    {
        const Feature& f = Features()[i];
        if (i == 0 || f.group != Features()[i - 1].group) u.headers.push_back(Control(L"STATIC", GroupTitle(f.group), 0, 0, 0, 10, 10, 0, u.bold));
        u.checks.push_back(Control(L"BUTTON", f.name, BS_AUTOCHECKBOX | WS_TABSTOP, 0, 0, 10, 10, IdOption + int(i)));
        u.notes.push_back(Control(L"STATIC", f.what, 0, 0, 0, 10, 10, 0));
    }
    u.overlayHeader = Control(L"STATIC", L"Overlay", 0, 0, 0, 10, 10, 0, u.bold);
    u.overlay = Control(L"BUTTON", L"Overlay and benchmarks", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 0, 10, 10, IdOverlay);
    u.overlayNote = Control(L"STATIC", L"F10 records a benchmark with a profile", 0, 0, 0, 10, 10, 0);
    u.overlayOn = OverlayEnabled(ReadOptions(Join(g_root, L"launcher.cfg")));
    SendMessageW(u.overlay, BM_SETCHECK, u.overlayOn ? BST_CHECKED : BST_UNCHECKED, 0);
    std::vector<Dependency> usable;
    for (auto& f : u.files.usable) usable.push_back(f.file);
    u.filesHeader = Control(L"STATIC", (L"Files from " + NamesOf(usable, &Dependency::maker)).c_str(), 0, 0, 0, 10, 10, 0, u.bold);
    u.filesButton = Control(L"BUTTON", L"Download...", WS_TABSTOP, 0, 0, 10, 10, IdFiles);
    u.filesNote = Control(L"STATIC", L"", 0, 0, 0, 10, 10, 0);
    u.offerText = Control(L"STATIC", kOfferText, 0, 0, 0, 10, 10, 0);
    u.accept = Control(L"BUTTON", L"", WS_TABSTOP, 0, 0, 10, 10, IdDownload);
    u.decline = Control(L"BUTTON", L"Not now", WS_TABSTOP, 0, 0, 10, 10, IdNoDownload);
    u.stop = Control(L"BUTTON", L"Cancel", WS_TABSTOP, 0, 0, 10, 10, IdStopDownload);
    u.progress = Control(PROGRESS_CLASSW, L"", 0, 0, 0, 10, 10, 0);
    SendMessageW(u.progress, PBM_SETRANGE32, 0, ProgressSteps);
    UpdateOffer();
    ShowStates(u.states);
    ShowScreen();
    RECT r; GetWindowRect(u.wnd, &r);
    SetWindowPos(u.wnd, nullptr, (GetSystemMetrics(SM_CXSCREEN) - (r.right - r.left)) / 2, (GetSystemMetrics(SM_CYSCREEN) - (r.bottom - r.top)) / 3, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    Tick();
    ShowWindow(u.wnd, SW_SHOW);
    SetForegroundWindow(u.wnd);
    SetTimer(u.wnd, 1, 100, nullptr);
    // the update check runs while the window counts down
    HWND wnd = u.wnd;
    std::thread([wnd] { Release rel = LatestRelease(); if (!rel.version.empty() && CompareVersions(rel.version, Version()) > 0) { g_ui.release = rel; PostMessageW(wnd, WmRelease, 0, 0); } }).detach();
    if (!u.offers.empty()) std::thread([wnd] { PostMessageW(wnd, WmOnline, IsOnline(), 0); }).detach();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        if (!IsDialogMessageW(u.wnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    DeleteObject(u.font); DeleteObject(u.bold);
    return u.result;
}

// ---------------------------------------------------------------- modes

static int Install()
{
    std::wstring game = FindGameDir();
    if (game.empty()) { MessageBoxW(nullptr, L"Garry's Mod was not found in the Steam library folders.", kTitle, MB_ICONERROR); return 2; }
    // a running game would load the rest of its gThruster64 files from the new release
    if (ProcessRunning(L"gmod_win64.exe") || ProcessRunning(L"gmod.exe"))
    {
        MessageBoxW(nullptr, L"Garry's Mod is running. Close it and run the installer again.", kTitle, MB_ICONINFORMATION);
        return 1;
    }
    std::wstring target = Join(game, L"gthruster64");
    std::wstring why;
    if (!InstallRelease(g_root, target, {}, why)) { MessageBoxW(nullptr, (L"Install failed: " + why).c_str(), kTitle, MB_ICONERROR); return 2; }
    std::wstring launcher = Join(target, kLauncher);
    std::wstring line = L"\"" + launcher + L"\" %command%";
    std::wstring msg = L"gThruster64 is installed in\n" + target + L"\n\nSteam starts it through Garry's Mod's launch option:\n" + line +
        L"\n\nSet this launch option now? (Your own launch options are kept.)";
    if (MessageBoxW(nullptr, msg.c_str(), kTitle, MB_YESNO | MB_ICONQUESTION) == IDYES)
    {
        if (ProcessRunning(L"steam.exe"))
        {
            ToClipboard(line);
            MessageBoxW(nullptr, (L"Steam is running, and it would overwrite the change when it exits.\n\nClose Steam and run the installer again, or paste the launch option (now on the clipboard) into Garry's Mod > Properties > Launch Options:\n\n" + line).c_str(), kTitle, MB_ICONINFORMATION);
        }
        else
        {
            const LaunchOptionEdit edit = EditLaunchOptions(launcher, false);
            const wchar_t* done = L"Done: start Garry's Mod from Steam as usual.";
            if (!edit.changed && edit.already) done = L"The launch option is already set: start Garry's Mod from Steam as usual.";
            else if (!edit.changed)
            {
                ToClipboard(line);
                done = L"No Steam account settings were found to change. Paste the launch option yourself (it is on the clipboard).";
            }
            MessageBoxW(nullptr, done, kTitle, MB_ICONINFORMATION);
        }
    }
    else
    {
        ToClipboard(line);
        MessageBoxW(nullptr, (L"The launch option is on the clipboard. Paste it into Garry's Mod > Properties > Launch Options:\n\n" + line).c_str(), kTitle, MB_ICONINFORMATION);
    }
    Log("installed %s into %s", Version().c_str(), Narrow(target).c_str());
    return 0;
}

static int Uninstall()
{
    if (MessageBoxW(nullptr, (L"Remove gThruster64 from\n" + g_root + L"\nand from Garry's Mod's launch option?").c_str(), kTitle, MB_YESNO | MB_ICONQUESTION) != IDYES) return 1;
    if (ProcessRunning(L"steam.exe"))
    {
        MessageBoxW(nullptr, L"Close Steam first: it would put the launch option back when it exits.", kTitle, MB_ICONINFORMATION);
        return 1;
    }
    EditLaunchOptions(Join(g_root, kLauncher), true);
    const bool stillNamed = LaunchOptionNamesLauncher();
    if (g_log) { fclose(g_log); g_log = nullptr; }
    if (stillNamed)
        MessageBoxW(nullptr, L"gThruster64's files are removed when you close this message, but Garry's Mod's launch option could not be changed and still names it.\n\n"
                             L"Clear it in Steam under Garry's Mod > Properties > Launch Options, or the game does not start.", kTitle, MB_ICONWARNING);
    else MessageBoxW(nullptr, L"gThruster64 is removed when you close this message. Garry's Mod starts as before.", kTitle, MB_ICONINFORMATION);
    // Windows does not delete a running program: the command waits about 2 s, and this process ends at once
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmdExe = Join(sys, L"cmd.exe");
    std::wstring cmd = QuoteArg(cmdExe) + L" /c ping -n 3 127.0.0.1 >nul & rmdir /s /q " + QuoteArg(g_root);
    STARTUPINFOW si{ sizeof si }; PROCESS_INFORMATION pi{};
    if (CreateProcessW(cmdExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, sys, &si, &pi))
    { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    return 0;
}

struct StartCheck { IntegrityResult files; DependencyCheck dependencies; BuildCheck build; bool moduleUsable = false; };

// Checks and repairs our files, and compares the game's with the tested builds.
static StartCheck CheckBeforeStart(const GameCommand& game)
{
    StartCheck check;
    check.files = CheckAndRepair(g_root, kLauncher);
    if (check.files.manifestMissing) Log("manifest.txt is missing or unreadable: the files are not checked");
    for (auto& f : check.files.repaired) Log("repaired %s", Narrow(f).c_str());
    for (auto& f : check.files.broken) Log("damaged and not repairable: %s", Narrow(f).c_str());
    check.dependencies = CheckDependencyFiles();
    check.moduleUsable = ModuleUsable(g_root, check.files) && !check.dependencies.unlistedFileStays;

    BuildHashes hashes(Join(g_root, L"gamehash-cache.txt"));
    check.build = CheckGameBuild(DirOf(GameExecutable(game, true)), ReadTestedBuilds(Join(g_root, L"tested-builds.txt")), hashes);
    if (check.build.listMissing) Log("tested-builds.txt lists no game build: safe mode");
    for (auto& f : check.build.changed) Log("game binary not tested with this release: %s", Narrow(f).c_str());
    return check;
}

static int Launch(const std::vector<std::wstring>& argv)
{
    // what Steam's %command% gave us; started by hand, the game next to our folder
    GameCommand game = ReadGameCommand(argv);
    if (game.exe.empty()) game.exe = Join(DirOf(g_root), L"gmod_win64.exe");
    DeleteReplacedFiles(g_root);
    Log("start: %s", Narrow(CommandLine(game.exe, game.args)).c_str());
    Log("started by process %s", ParentProcess().c_str());

    StartCheck check = CheckBeforeStart(game);

    // GT64_LAUNCH=on or off: started by "gthruster64 stress" for a benchmark pass, with or
    // without gThruster64, so both modes take this same path; no window and no overlay
    wchar_t forced[8] = L"";
    GetEnvironmentVariableW(L"GT64_LAUNCH", forced, 8);
    bool unattended = !_wcsicmp(forced, L"on") || !_wcsicmp(forced, L"off");
    int choice = unattended ? (!_wcsicmp(forced, L"on") ? 1 : 2) : Config("show_window") == "0" ? 1 : ShowLauncher(StartStatus(check.files, check.build, check.moduleUsable), check.dependencies);
    if (choice == 3)
    {
        std::wstring why;
        if (ShouldInstallUpdate(Version(), g_ui.release.version, UserAnswer::Yes) && ApplyUpdate(g_ui.release, why))
        {
            Log("updated to %s", g_ui.release.version.c_str());
            // the new launcher continues with the same command
            std::wstring self = Join(g_root, kLauncher);
            std::wstring cmd = CommandLine(self, std::vector<std::wstring>(argv.begin() + 1, argv.end()));
            STARTUPINFOW si{ sizeof si }; PROCESS_INFORMATION pi{};
            if (CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi))
            {
                CloseHandle(pi.hThread);
                WaitForSingleObject(pi.hProcess, INFINITE);     // Steam keeps tracking this process
                CloseHandle(pi.hProcess);
                return 0;
            }
            why = L"the new launcher did not start";
        }
        Log("update failed: %s", Narrow(why).c_str());
        check = CheckBeforeStart(game);      // the files may not be the ones checked above
        MessageBoxW(nullptr, (L"The update was not installed: " + why + L"\n" + (check.moduleUsable ? L"Garry's Mod starts with the current version."
                              : StartStatus(check.files, check.build, false))).c_str(), kTitle, MB_ICONWARNING);
        choice = 1;
    }
    const bool enabled = choice == 1 && check.moduleUsable, safe = !check.build.known;
    // with the experimental DirectX 12 renderer, the game's console goes to garrysmod\console.log
    // (-condebug), so an engine error message on a failed start is kept
    if (enabled)
    {
        const bool d3d12 = DirectX12On();
        bool has = false;
        for (auto& a : game.args) has |= _wcsicmp(a.c_str(), L"-condebug") == 0;
        if (d3d12 && !has) game.args.push_back(L"-condebug");
    }
    // cleared too: a launcher that started this one may have set it
    SetEnvironmentVariableW(L"GTHRUSTER64_SAFE_MODE", enabled && safe ? L"1" : nullptr);
    std::wstring exe = GameExecutable(game, enabled);
    bool loaded = false;
    HANDLE p = StartGame(exe, game.args, enabled ? Join(g_root, kModule) : L"", loaded);
    if (!p) { MessageBoxW(nullptr, (L"Garry's Mod could not be started:\n" + exe).c_str(), kTitle, MB_ICONERROR); return 2; }
    Log("game started%s%s", enabled ? " with gThruster64" : " without gThruster64", enabled && safe ? " (safe mode)" : "");
    if (enabled && loaded && !safe && !unattended) StartCompanion(GetProcessId(p));     // the overlay reads the module's telemetry, which safe mode does not write
    ULONGLONG started = GetTickCount64();
    WaitForSingleObject(p, INFINITE);
    DWORD code = 0; GetExitCodeProcess(p, &code);
    CloseHandle(p);
    ULONGLONG ran = GetTickCount64() - started;
    Log("game exited (%lu) after %llu s", code, ran / 1000);
    // the experimental renderer did not get the game going: offer to switch it off
    if (enabled && !safe && !unattended && ran < 30000)
    {
        std::wstring opts = Join(g_root, L"gthruster-options.txt");
        auto file = ReadOptions(opts);
        bool d3d12 = false;
        for (auto& o : file) d3d12 |= o.key == "shaderapi_d3d12" && o.on;
        if (d3d12 && MessageBoxW(nullptr, L"Garry's Mod closed while starting with the experimental DirectX 12 renderer on.\n\n"
                                          L"Switch the DirectX 12 renderer off for the next start? (The log is in gthruster64-dll.log.)",
                                 kTitle, MB_YESNO | MB_ICONQUESTION) == IDYES)
        {
            WriteOptions(opts, { { "shaderapi_d3d12", false } });
            Log("DirectX 12 renderer switched off after a failed start");
        }
    }
    return int(code);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    g_root = DirOf(SelfPath());
    auto argv = SplitArgs(GetCommandLineW());
    int r;
    // double-clicked in an unpacked release (not inside Garry's Mod's folder): install
    bool inGame = Exists(Join(DirOf(g_root), L"gmod_win64.exe"));
    if ((argv.size() > 1 && argv[1] == L"--install") || (argv.size() == 1 && !inGame)) r = Install();
    else if (argv.size() > 2 && argv[1] == L"--install-to")
    {
        // files only, into <game folder>\gthruster64 (tests and manual installs; no launch option). The folders named after it
        // are searched for the files of AMD and NVIDIA
        std::wstring why;
        r = InstallRelease(g_root, Join(argv[2], L"gthruster64"), { argv.begin() + 3, argv.end() }, why) ? 0 : 2;
        if (r) Log("install-to failed: %s", Narrow(why).c_str());
    }
    else if (argv.size() > 1 && argv[1] == L"--uninstall") r = Uninstall();
    else if (argv.size() > 2 && argv[1] == L"--record-build")
    {
        // development: add this computer's game binaries as a tested build
        std::wstring game = argv.size() > 3 ? argv[3] : FindGameDir();
        BuildHashes hashes(Join(g_root, L"gamehash-cache.txt"));
        std::string block = BuildBlock(game, Narrow(argv[2]), hashes), text;
        ReadAll(Join(g_root, L"tested-builds.txt"), text);
        r = WriteAll(Join(g_root, L"tested-builds.txt"), text + block) ? 0 : 2;
    }
    else r = Launch(argv);
    if (g_log) fclose(g_log);
    return r;
}
