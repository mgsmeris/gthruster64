// gThruster64 launcher: the parts with no window or network, tested by launchertest.cpp.
//
// Layout in the game folder (docs/distribution.md):
//   <GarrysMod>\gthruster64\gthruster64-launcher.exe   started by Steam: "<launcher>" %command%
//   <GarrysMod>\gthruster64\gthruster64-ingame.dll     the module
//   <GarrysMod>\gthruster64\gthruster-options.txt      the feature switches (the user's; not checked)
//   <GarrysMod>\gthruster64\manifest.txt               "<sha256> <size> <path>" per shipped file
//   <GarrysMod>\gthruster64\pristine\...               a second copy of each shipped file (repairs)
//   <GarrysMod>\gthruster64\tested-builds.txt          game binary hashes this release was tested with
//   <GarrysMod>\gthruster64\version.txt, launcher.cfg
#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <map>
#include <string>
#include <vector>

namespace gtl
{
// ---------------------------------------------------------------- files and hashes

inline std::wstring Join(const std::wstring& a, const std::wstring& b)
{
    if (a.empty()) return b;
    return a.back() == L'\\' || a.back() == L'/' ? a + b : a + L"\\" + b;
}
inline std::wstring DirOf(const std::wstring& p)
{
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}
inline std::wstring FileOf(const std::wstring& p)
{
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
inline bool Exists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
inline bool DirExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
inline void MakeDirs(const std::wstring& dir)
{
    if (dir.empty() || DirExists(dir)) return;
    MakeDirs(DirOf(dir));
    CreateDirectoryW(dir.c_str(), nullptr);
}
inline std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
inline std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
inline bool ReadAll(const std::wstring& p, std::string& out)
{
    out.clear();
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    out.resize(size_t(sz.QuadPart));
    DWORD got = 0;
    bool ok = out.empty() || (ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size());
    CloseHandle(h);
    return ok;
}
// Written to a temporary file next to the target, then moved over it.
inline bool WriteAll(const std::wstring& p, const std::string& data)
{
    MakeDirs(DirOf(p));
    std::wstring tmp = p + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = data.empty() || (WriteFile(h, data.data(), DWORD(data.size()), &put, nullptr) && put == data.size());
    CloseHandle(h);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
inline bool CopyOver(const std::wstring& from, const std::wstring& to)
{
    MakeDirs(DirOf(to));
    return CopyFileW(from.c_str(), to.c_str(), FALSE) != 0;
}

// SHA-256 of a file as 64 lowercase hex digits; empty when it cannot be read.
inline std::string Sha256File(const std::wstring& path, uint64_t* sizeOut = nullptr)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0)
    {
        std::vector<uint8_t> buf(1 << 20);
        DWORD got = 0;
        uint64_t total = 0;
        bool ok = true;
        while (ReadFile(f, buf.data(), DWORD(buf.size()), &got, nullptr) && got)
        {
            if (BCryptHashData(h, buf.data(), got, 0) != 0) { ok = false; break; }
            total += got;
        }
        uint8_t d[32];
        if (ok && BCryptFinishHash(h, d, 32, 0) == 0)
        {
            static const char* x = "0123456789abcdef";
            for (uint8_t b : d) { hex += x[b >> 4]; hex += x[b & 15]; }
            if (sizeOut) *sizeOut = total;
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return hex;
}

inline std::vector<std::string> Lines(const std::string& text)
{
    std::vector<std::string> out;
    size_t a = 0;
    while (a <= text.size())
    {
        size_t b = text.find('\n', a);
        if (b == std::string::npos) b = text.size();
        std::string l = text.substr(a, b - a);
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ' || l.back() == '\t')) l.pop_back();
        if (!l.empty()) out.push_back(l);
        a = b + 1;
    }
    return out;
}

// ---------------------------------------------------------------- integrity

struct ManifestEntry { std::string sha; uint64_t size = 0; std::wstring path; };   // path relative to the install folder

inline std::vector<ManifestEntry> ReadManifest(const std::wstring& file)
{
    std::vector<ManifestEntry> out;
    std::string text;
    if (!ReadAll(file, text)) return out;
    for (auto& l : Lines(text))
    {
        if (l[0] == '#') continue;
        size_t a = l.find(' '), b = a == std::string::npos ? a : l.find(' ', a + 1);
        if (b == std::string::npos) continue;
        ManifestEntry e;
        e.sha = l.substr(0, a);
        e.size = _strtoui64(l.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
        e.path = Widen(l.substr(b + 1));
        if (e.sha.size() == 64 && !e.path.empty() && e.path.find(L"..") == std::wstring::npos) out.push_back(e);
    }
    return out;
}
inline std::string ManifestText(const std::vector<ManifestEntry>& m)
{
    std::string t = "# gThruster64 shipped files: sha256 size path\n";
    for (auto& e : m) t += e.sha + " " + std::to_string(e.size) + " " + Narrow(e.path) + "\n";
    return t;
}
// The manifest of files in a folder (for packaging and tests).
inline std::vector<ManifestEntry> MakeManifest(const std::wstring& root, const std::vector<std::wstring>& files)
{
    std::vector<ManifestEntry> m;
    for (auto& f : files)
    {
        ManifestEntry e;
        e.path = f;
        e.sha = Sha256File(Join(root, f), &e.size);
        if (!e.sha.empty()) m.push_back(e);
    }
    return m;
}

struct IntegrityResult
{
    int ok = 0;
    std::vector<std::wstring> repaired, broken;    // broken: neither the file nor its pristine copy is right
};

// Every shipped file is checked; a missing or changed one is put back from pristine\ when that
// copy is right. `skip` (the running launcher) is checked but never rewritten.
inline IntegrityResult CheckAndRepair(const std::wstring& root, const std::wstring& skip = L"")
{
    IntegrityResult r;
    for (auto& e : ReadManifest(Join(root, L"manifest.txt")))
    {
        std::wstring file = Join(root, e.path);
        uint64_t size = 0;
        if (Sha256File(file, &size) == e.sha && size == e.size) { r.ok++; continue; }
        if (!skip.empty() && _wcsicmp(e.path.c_str(), skip.c_str()) == 0) { r.broken.push_back(e.path); continue; }
        std::wstring good = Join(Join(root, L"pristine"), e.path);
        if (Sha256File(good) == e.sha && CopyOver(good, file) && Sha256File(file) == e.sha) r.repaired.push_back(e.path);
        else r.broken.push_back(e.path);
    }
    return r;
}

// ---------------------------------------------------------------- game build

// The game binaries the module patches or depends on, relative to the game folder.
inline const std::vector<std::wstring>& GameBinaries()
{
    static const std::vector<std::wstring> list = {
        L"gmod_win64.exe", L"bin\\win64\\engine.dll", L"garrysmod\\bin\\win64\\client.dll", L"garrysmod\\bin\\win64\\server.dll",
        L"bin\\win64\\materialsystem.dll", L"bin\\win64\\shaderapidx9.dll", L"bin\\win64\\studiorender.dll",
        L"garrysmod\\bin\\win64\\lua_shared.dll", L"garrysmod\\bin\\win64\\game_shader_generic_garrysmod.dll", L"bin\\win64\\tier0.dll", L"bin\\win64\\vstdlib.dll", L"bin\\win64\\datacache.dll",
        L"bin\\win64\\stdshader_dx9.dll", L"bin\\win64\\filesystem_stdio.dll", L"bin\\win64\\vphysics.dll",
    };
    return list;
}

// Hashes of the game binaries, cached by size and write time (a cache line: size mtime sha path).
class BuildHashes
{
public:
    explicit BuildHashes(std::wstring cacheFile) : cache(std::move(cacheFile)) { Load(); }

    std::string Hash(const std::wstring& gameDir, const std::wstring& rel)
    {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(Join(gameDir, rel).c_str(), GetFileExInfoStandard, &a)) return "missing";
        uint64_t size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
        uint64_t mt = (uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
        std::string key = Narrow(rel);
        auto it = entries.find(key);
        if (it != entries.end() && it->second.size == size && it->second.mtime == mt) return it->second.sha;
        std::string sha = Sha256File(Join(gameDir, rel));
        if (sha.empty()) return "unreadable";
        entries[key] = { size, mt, sha };
        dirty = true;
        return sha;
    }
    void Save()
    {
        if (!dirty) return;
        std::string t;
        for (auto& [k, v] : entries) t += std::to_string(v.size) + " " + std::to_string(v.mtime) + " " + v.sha + " " + k + "\n";
        WriteAll(cache, t);
        dirty = false;
    }

private:
    struct E { uint64_t size, mtime; std::string sha; };
    std::wstring cache;
    std::map<std::string, E> entries;
    bool dirty = false;
    void Load()
    {
        std::string text;
        if (!ReadAll(cache, text)) return;
        for (auto& l : Lines(text))
        {
            char sha[80] = {}; unsigned long long size = 0, mt = 0; int used = 0;
            if (sscanf_s(l.c_str(), "%llu %llu %79s %n", &size, &mt, sha, unsigned(sizeof sha), &used) >= 3 && used > 0)
                entries[l.substr(size_t(used))] = { size, mt, sha };
        }
    }
};

// tested-builds.txt: blocks separated by "build <name>" lines, each "<sha256> <path>" per binary.
struct TestedBuild { std::string name; std::map<std::string, std::string> sha; };
inline std::vector<TestedBuild> ReadTestedBuilds(const std::wstring& file)
{
    std::vector<TestedBuild> out;
    std::string text;
    if (!ReadAll(file, text)) return out;
    for (auto& l : Lines(text))
    {
        if (l[0] == '#') continue;
        if (!l.compare(0, 6, "build ")) { out.push_back({ l.substr(6), {} }); continue; }
        size_t a = l.find(' ');
        if (a == std::string::npos || out.empty()) continue;
        out.back().sha[l.substr(a + 1)] = l.substr(0, a);
    }
    return out;
}

struct BuildCheck { bool known = false; std::string build; std::vector<std::wstring> changed; };

// The game binaries against every tested build: known when one matches in full. Otherwise the
// files that differ from the closest build are listed.
inline BuildCheck CheckGameBuild(const std::wstring& gameDir, const std::vector<TestedBuild>& tested, BuildHashes& hashes)
{
    BuildCheck r;
    std::map<std::string, std::string> now;
    for (auto& rel : GameBinaries()) now[Narrow(rel)] = hashes.Hash(gameDir, rel);
    hashes.Save();
    size_t best = SIZE_MAX;
    for (auto& b : tested)
    {
        std::vector<std::wstring> diff;
        for (auto& [path, sha] : b.sha)
        {
            auto it = now.find(path);
            if (it == now.end() || it->second != sha) diff.push_back(Widen(path));
        }
        if (b.sha.empty()) continue;
        if (diff.empty()) { r.known = true; r.build = b.name; r.changed.clear(); return r; }
        if (diff.size() < best) { best = diff.size(); r.changed = diff; }
    }
    if (tested.empty()) r.changed = { L"(no tested builds listed)" };
    return r;
}
inline std::string BuildBlock(const std::wstring& gameDir, const std::string& name, BuildHashes& hashes)
{
    std::string t = "build " + name + "\n";
    for (auto& rel : GameBinaries()) t += hashes.Hash(gameDir, rel) + " " + Narrow(rel) + "\n";
    hashes.Save();
    return t;
}

// ---------------------------------------------------------------- Steam launch option

// The launch option that starts the launcher: "<launcher>" %command%, put in front of what the
// user already had. Unchanged when it is there already.
inline std::wstring ComposeLaunchOption(const std::wstring& old, const std::wstring& launcher)
{
    std::wstring ours = L"\"" + launcher + L"\" %command%";
    if (old.find(L"\"" + launcher + L"\"") != std::wstring::npos) return old;
    size_t c = old.find(L"%command%");
    if (c != std::wstring::npos) return old.substr(0, c) + ours + old.substr(c + 9);
    if (old.find_first_not_of(L" \t") == std::wstring::npos) return ours;
    return ours + L" " + old;
}
// The launch option without the launcher (uninstall).
inline std::wstring RemoveLaunchOption(const std::wstring& opt, const std::wstring& launcher)
{
    std::wstring ours = L"\"" + launcher + L"\" ";
    size_t p = opt.find(ours);
    if (p == std::wstring::npos) return opt;
    std::wstring r = opt.substr(0, p) + opt.substr(p + ours.size());
    // "%command%" alone, or leading the user's own options, was ours: Steam passes options without it
    if (r == L"%command%") return L"";
    if (!r.compare(0, 10, L"%command% ") && r.find(L"%command%", 10) == std::wstring::npos && p == 0) return r.substr(10);
    return r;
}

inline std::string VdfEscape(const std::string& s)
{
    std::string o;
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; }
    return o;
}
inline std::string VdfUnescape(const std::string& s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); i++) { if (s[i] == '\\' && i + 1 < s.size()) i++; o += s[i]; }
    return o;
}

// localconfig.vdf edits. Steam keeps launch options at
// UserLocalConfigStore/Software/Valve/Steam/apps/<appid>/LaunchOptions. The text is edited in
// place so everything else stays byte for byte. Returns false when the apps block is not there.
struct VdfToken { size_t begin, end; int kind; std::string text; };   // kind: 0 string, 1 '{', 2 '}'
inline std::vector<VdfToken> VdfTokens(const std::string& t)
{
    std::vector<VdfToken> out;
    size_t i = 0;
    while (i < t.size())
    {
        char c = t[i];
        if (c == '/' && i + 1 < t.size() && t[i + 1] == '/') { while (i < t.size() && t[i] != '\n') i++; continue; }
        if (c == '{' || c == '}') { out.push_back({ i, i + 1, c == '{' ? 1 : 2, {} }); i++; continue; }
        if (c == '"')
        {
            size_t b = i++;
            std::string s;
            while (i < t.size() && t[i] != '"') { if (t[i] == '\\' && i + 1 < t.size()) { s += t[i]; i++; } s += t[i]; i++; }
            out.push_back({ b, i + 1, 0, VdfUnescape(s) });
            i++;
            continue;
        }
        i++;
    }
    return out;
}
inline bool IEq(const std::string& a, const char* b) { return _stricmp(a.c_str(), b) == 0; }

// No block for the app yet: one is added to apps with the launch option (set), or none read (get).
inline bool VdfAddAppBlock(std::string& text, const std::string& appid, std::string* get, const std::string* set)
{
    auto tk = VdfTokens(text);
    std::vector<std::string> path;
    std::string pendingKey;
    bool havePending = false;
    for (size_t i = 0; i < tk.size(); i++)
    {
        const VdfToken& k = tk[i];
        if (k.kind == 1) { path.push_back(havePending ? pendingKey : std::string()); havePending = false; continue; }
        if (k.kind == 2)
        {
            // the end of the apps block without our app: add it (set only)
            if (path.size() == 5 && IEq(path[4], "apps") && IEq(path[3], "Steam"))
            {
                if (get) get->clear();
                if (!set) return true;
                std::string add = "\t\"" + appid + "\"\n\t{\n\t\t\"LaunchOptions\"\t\t\"" + VdfEscape(*set) + "\"\n\t}\n";
                text.insert(k.begin, add);
                return true;
            }
            if (!path.empty()) path.pop_back();
            continue;
        }
        if (!havePending) { pendingKey = k.text; havePending = true; continue; }
        // a key/value pair: pendingKey = value k
        havePending = false;
    }
    (void)get;
    return false;
}

// The same walk, finding the app block first (separate so the common case stays readable).
inline bool VdfAppLaunchOptions(std::string& text, const std::string& appid, std::string* get, const std::string* set)
{
    auto tk = VdfTokens(text);
    std::vector<std::string> path;
    std::string key;
    bool haveKey = false;
    for (size_t i = 0; i < tk.size(); i++)
    {
        const VdfToken& t = tk[i];
        if (t.kind == 1)
        {
            path.push_back(haveKey ? key : std::string());
            haveKey = false;
            // inside UserLocalConfigStore/Software/Valve/Steam/apps/<appid>
            if (path.size() == 6 && IEq(path[4], "apps") && IEq(path[3], "Steam") && path[5] == appid)
            {
                // find LaunchOptions at this depth, or the block's end
                int depth = 0;
                bool k2 = false;
                std::string kk;
                for (size_t j = i + 1; j < tk.size(); j++)
                {
                    const VdfToken& u = tk[j];
                    if (u.kind == 1) { depth++; k2 = false; continue; }
                    if (u.kind == 2)
                    {
                        if (depth-- > 0) continue;
                        if (get) get->clear();
                        if (set)
                        {
                            // indentation of the closing brace + one tab
                            size_t ls = text.rfind('\n', u.begin);
                            std::string indent = ls == std::string::npos ? "" : text.substr(ls + 1, u.begin - ls - 1);
                            text.insert(u.begin, "\t\"LaunchOptions\"\t\t\"" + VdfEscape(*set) + "\"\n" + indent);
                        }
                        return true;
                    }
                    if (depth != 0) continue;
                    if (!k2) { kk = u.text; k2 = true; continue; }
                    k2 = false;
                    if (IEq(kk, "LaunchOptions"))
                    {
                        if (get) *get = u.text;
                        if (set) text.replace(u.begin, u.end - u.begin, "\"" + VdfEscape(*set) + "\"");
                        return true;
                    }
                }
                return false;
            }
            continue;
        }
        if (t.kind == 2) { if (!path.empty()) path.pop_back(); haveKey = false; continue; }
        if (!haveKey) { key = t.text; haveKey = true; }
        else haveKey = false;
    }
    // no block for the app: add one to apps
    return VdfAddAppBlock(text, appid, get, set);
}

// ---------------------------------------------------------------- start-up decisions

// What Steam's %command% gave the launcher: the game's executable and its arguments.
struct GameCommand { std::wstring exe; std::vector<std::wstring> args; };

inline std::vector<std::wstring> SplitArgs(const wchar_t* cmdLine)
{
    std::vector<std::wstring> out;
    int n = 0;
    LPWSTR* a = CommandLineToArgvW(cmdLine, &n);
    if (!a) return out;
    for (int i = 0; i < n; i++) out.push_back(a[i]);
    LocalFree(a);
    return out;
}

// The executable to start. The module is 64-bit: with gThruster64 on, a 32-bit gmod.exe from
// Steam becomes gmod_win64.exe in the same folder (same arguments). Off, Steam's command runs as given.
inline std::wstring GameExecutable(const GameCommand& c, bool enabled)
{
    if (!enabled) return c.exe;
    std::wstring dir = DirOf(c.exe), name = FileOf(c.exe);
    if (_wcsicmp(name.c_str(), L"gmod.exe") == 0 && Exists(Join(dir, L"gmod_win64.exe"))) return Join(dir, L"gmod_win64.exe");
    return c.exe;
}

inline std::wstring QuoteArg(const std::wstring& a)
{
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring o = L"\"";
    for (size_t i = 0; i < a.size(); i++)
    {
        size_t bs = 0;
        while (i < a.size() && a[i] == L'\\') { bs++; i++; }
        if (i == a.size()) { o.append(bs * 2, L'\\'); break; }
        if (a[i] == L'"') { o.append(bs * 2 + 1, L'\\'); o += L'"'; }
        else { o.append(bs, L'\\'); o += a[i]; }
    }
    return o + L"\"";
}
inline std::wstring CommandLine(const std::wstring& exe, const std::vector<std::wstring>& args)
{
    std::wstring c = QuoteArg(exe);
    for (auto& a : args) c += L" " + QuoteArg(a);
    return c;
}

// "1.2.10" > "1.2.9"; a leading 'v' is ignored.
inline int CompareVersions(std::string a, std::string b)
{
    if (!a.empty() && (a[0] == 'v' || a[0] == 'V')) a.erase(0, 1);
    if (!b.empty() && (b[0] == 'v' || b[0] == 'V')) b.erase(0, 1);
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size())
    {
        unsigned long x = 0, y = 0;
        while (i < a.size() && a[i] != '.') { if (a[i] >= '0' && a[i] <= '9') x = x * 10 + unsigned(a[i] - '0'); i++; }
        while (j < b.size() && b[j] != '.') { if (b[j] >= '0' && b[j] <= '9') y = y * 10 + unsigned(b[j] - '0'); j++; }
        if (x != y) return x < y ? -1 : 1;
        i++; j++;
    }
    return 0;
}

enum class UserAnswer { None, Yes, No };
// An update is installed only when it is newer and the user said yes to that version.
inline bool ShouldInstallUpdate(const std::string& current, const std::string& latest, UserAnswer answer)
{
    return !latest.empty() && CompareVersions(latest, current) > 0 && answer == UserAnswer::Yes;
}

// ---------------------------------------------------------------- options file

struct Option { std::string key; bool on = false; };
inline std::vector<Option> ReadOptions(const std::wstring& file)
{
    std::vector<Option> out;
    std::string text;
    if (!ReadAll(file, text)) return out;
    for (auto& l : Lines(text))
    {
        if (l[0] == '#') continue;
        size_t e = l.find('=');
        if (e == std::string::npos || e == 0) continue;
        std::string k = l.substr(0, e);
        bool on = e + 1 < l.size() && l[e + 1] == '1';
        bool found = false;
        for (auto& o : out) if (o.key == k) { o.on = on; found = true; }      // the last line counts
        if (!found) out.push_back({ k, on });
    }
    return out;
}
// Each option's line is rewritten in place; other lines (comments, values) stay.
inline bool WriteOptions(const std::wstring& file, const std::vector<Option>& opts)
{
    std::string text, out;
    ReadAll(file, text);
    std::map<std::string, bool> want;
    for (auto& o : opts) want[o.key] = o.on;
    std::map<std::string, bool> done;
    for (auto& l : Lines(text))
    {
        size_t e = l.find('=');
        if (l[0] != '#' && e != std::string::npos) done.emplace(l.substr(0, e), false);   // present: never appended
        if (l[0] != '#' && e != std::string::npos && want.count(l.substr(0, e)) && e + 2 >= l.size())
        {
            std::string k = l.substr(0, e);
            if (done[k]) continue;
            out += k + "=" + (want[k] ? "1" : "0") + "\n";
            done[k] = true;
            continue;
        }
        out += l + "\n";
    }
    for (auto& o : opts) if (!done.count(o.key)) out += o.key + "=" + (o.on ? "1" : "0") + "\n";
    return WriteAll(file, out);
}
// ---------------------------------------------------------------- the Settings screen's switches

enum class Group { Recommended, Experimental, Diagnostics };
struct Feature { const char* key; const wchar_t* name; const wchar_t* what; Group group; bool recommended; };
inline const std::vector<Feature>& Features()
{
    static const std::vector<Feature> list = {
        { "lua_vm", L"Newer Lua engine", L"GMod's Lua runs on LuaJIT 2.1 (faster scripts)", Group::Recommended, true },
        { "render_thread", L"Render thread", L"draw calls run on their own thread", Group::Recommended, true },
        { "worker_pool", L"More worker threads", L"engine jobs use more of your CPU cores", Group::Recommended, true },
        { "threaded_bones", L"Threaded animation", L"bone setup on worker threads", Group::Recommended, true },
        { "lookup_cache", L"File lookup cache", L"missing-file checks answered from memory", Group::Recommended, true },
        { "large_block_allocator", L"Faster big allocations", L"large memory blocks reused, not reallocated", Group::Recommended, true },
        { "texture_lowres", L"Textures load low-res first", L"less stutter when new textures appear", Group::Recommended, true },
        { "model_staging", L"Faster model building", L"less stutter when models spawn", Group::Recommended, true },
        { "loading_responsive", L"Responsive loading", L"the loading screen keeps moving", Group::Recommended, true },
        { "loading_readahead", L"Faster repeat loading", L"files of maps you loaded before are read ahead", Group::Recommended, true },
        { "loading_bar", L"Steady loading bar", L"the bar follows the time a map took last time", Group::Recommended, true },
        { "pack_cache", L"Faster map files", L"a map's compressed textures are unpacked ahead", Group::Recommended, true },
        { "image_resize", L"Faster picture loading", L"less stutter when scripts load PNG or JPG files", Group::Recommended, true },
        { "ik_lock_check", L"Animation crash fix", L"player models broken by a server's addon", Group::Recommended, true },
        { "light_cache", L"Faster static lighting", L"lights out of view are skipped", Group::Recommended, true },
        { "light_styles", L"Faster light styles", L"only lights with a style are visited", Group::Recommended, true },
        { "disp_shadows", L"Faster terrain shadows", L"shadow step on displacements rewritten", Group::Recommended, true },
        { "physics_isqrt", L"Faster physics maths", L"inverse square root, same results", Group::Recommended, true },
        { "material_cache", L"Faster material lookup", L"known material names skip the string work", Group::Recommended, true },
        { "ents_getall", L"Faster ents.GetAll", L"entity table built directly", Group::Recommended, true },
        { "trace_results", L"Faster trace results", L"util.Trace* result tables filled directly", Group::Recommended, true },
        { "fast_profiler", L"Lighter stutter report", L"the engine's profiler records at less cost", Group::Recommended, true },
        { "shaderapi_d3d12", L"DirectX 12 renderer", L"native D3D12; not finished, may not start", Group::Experimental, false },
        { "engine_load", L"Our own map load", L"map files read ahead and unpacked on worker threads; not tested in game", Group::Experimental, false },
        { "load_frames", L"Loading screen as normal frames", L"drawn every 50 to 100 ms through the whole load, window messages taken; not tested in game", Group::Experimental, false },
        { "gfx_aniso", L"Sharper textures at a slant", L"16x anisotropic filtering of world and model textures; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_mip_bias", L"Sharper distant textures", L"a finer mip level is chosen for world and model textures; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_aa", L"Smooth edges", L"anti-aliasing of the scene before the interface; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_shadow_res", L"Sharper flashlight shadows", L"flashlight and projected texture shadow maps of 2048 pixels; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_ssao", L"Ambient occlusion", L"darker corners and creases from the scene's depth; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_soft_shadows", L"Soft flashlight shadows", L"filtered edges on flashlight and projected texture shadows; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_hdr_tonemap", L"Filmic HDR look", L"a film-style curve on HDR maps instead of Source's tone scale; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_reversed_z", L"Less flicker on distant surfaces", L"float depth buffers with the near plane at 1, so overlapping surfaces far away stop fighting; needs the DirectX 12 renderer", Group::Experimental, false },
        { "gfx_gpu_flex", L"Flex on the graphics card", L"model shaders on their shader model 3.0 paths, with facial and body flex on the graphics card; needs the DirectX 12 renderer", Group::Experimental, false },
        { "engine_frame", L"Our own frame loop", L"the frame limiter's wait does useful work; not tested in game", Group::Experimental, false },
        { "pass_jobs", L"Bone passes on shared workers", L"threaded bone setup runs on our job workers; not tested in game", Group::Experimental, false },
        { "gc_worker", L"Lua cleanup on a second thread", L"needs the newer Lua engine; not tested in game", Group::Experimental, false },
        { "mod_studiorender", L"Our model renderer", L"gThruster64's studiorender.dll draws models; needs the DirectX 12 renderer; not tested in game", Group::Experimental, false },
        { "mod_materialsystem", L"Our material system", L"gThruster64's materialsystem.dll, with materials streamed in; not tested in game", Group::Experimental, false },
        { "mod_shaderapi", L"Our shader API as a DLL", L"gThruster64's shaderapidx9.dll in place of the DirectX 12 renderer's hook; not tested in game", Group::Experimental, false },
        { "mod_filesystem", L"Our file system", L"gThruster64's filesystem_stdio.dll, reads on background threads; not tested in game", Group::Experimental, false },
        { "mod_datacache", L"Our model cache", L"gThruster64's datacache.dll, models loaded on background threads; needs our file system; not tested in game", Group::Experimental, false },
        { "diag_jit", L"JIT report", L"Lua JIT statistics in the log; costs time", Group::Diagnostics, false },
        { "diag_file_opens", L"File open report", L"every file the game opens, in the log; costs time", Group::Diagnostics, false },
        { "shadow_stats", L"Shadow report", L"shadow counts in the log", Group::Diagnostics, false },
    };
    return list;
}
// Switches that only change how another switch's feature works and do nothing while that one
// is off. Set in the file, not on the Settings screen.
struct Dependent { const char* key; const char* parent; };
inline const std::vector<Dependent>& DependentSwitches()
{
    static const std::vector<Dependent> list = {
        { "jit_coverage", "lua_vm" }, { "gc_udata_move", "lua_vm" }, { "gc_pacing", "lua_vm" },
        { "lua_pairs_order", "lua_vm" },
        { "shaderapi_constant_reuse", "shaderapi_d3d12" }, { "shaderapi_depth_only_draws", "shaderapi_d3d12" },
        { "shaderapi_warmup", "shaderapi_d3d12" }, { "shaderapi_texture_heaps", "shaderapi_d3d12" },
        { "render_wait_idle", "engine_frame" }, { "render_queue_idle", "engine_frame" }, { "async_server_idle", "engine_frame" },
    };
    return list;
}
// Switches no longer offered, kept off: the replaced Direct3D 9 to 12 translation layer, and
// background model loading (async_models), which was never measured in game.
inline const std::vector<const char*>& RetiredSwitches()
{
    static const std::vector<const char*> list = { "render_d3d12", "render_d3d12_thread", "render_d3d12_lists", "d3d9_census", "async_models" };
    return list;
}
// The file's switches for the Settings screen, in its order; a switch not in the file is off.
inline std::vector<Option> FeatureStates(const std::vector<Option>& file)
{
    std::vector<Option> out;
    for (auto& f : Features())
    {
        bool on = false;
        for (auto& o : file) if (o.key == f.key) on = o.on;
        out.push_back({ f.key, on });
    }
    return out;
}
inline std::vector<Option> RecommendedStates()
{
    std::vector<Option> out;
    for (auto& f : Features()) out.push_back({ f.key, f.recommended });
    return out;
}
// What Save writes: the screen's switches, and the retired ones off.
inline std::vector<Option> SettingsToSave(const std::vector<Option>& screen)
{
    std::vector<Option> out = screen;
    for (const char* k : RetiredSwitches()) out.push_back({ k, false });
    return out;
}

// ---------------------------------------------------------------- installing a release

// The DLLs of the release that other DLLs load by their full path, relative to the install folder. They sit in
// bin\win64 beside the replacements that need them (redirect.h), are in the manifest like every shipped file, and so are
// checked and repaired with it.
inline const std::vector<std::wstring>& SharedDlls()
{
    static const std::vector<std::wstring> list = { L"gthruster64_core.dll", L"bin\\win64\\g64stream.dll", L"bin\\win64\\g64render.dll" };
    return list;
}

// Adds the options a release introduces to the user's file, keeping the user's choices.
inline void MergeOptions(const std::wstring& fromPackage, const std::wstring& user);

// Copies a verified release folder into `target`: shipped files, their pristine copies, the manifest and metadata. The
// user's options and launcher.cfg are kept (new options added). `running` is the launcher's own file: it is renamed aside
// before it is replaced (allowed while it runs) and deleted at the next start.
inline bool InstallFiles(const std::wstring& package, const std::wstring& target, const std::wstring& running, std::wstring& why)
{
    auto files = ReadManifest(Join(package, L"manifest.txt"));
    if (files.empty()) { why = L"the release has no manifest.txt"; return false; }
    for (auto& e : files)
        if (Sha256File(Join(package, e.path)) != e.sha) { why = L"the release's " + e.path + L" does not match its manifest"; return false; }
    for (auto& e : files)
    {
        std::wstring to = Join(target, e.path);
        if (!_wcsicmp(to.c_str(), running.c_str()))
        {
            DeleteFileW((to + L".old").c_str());
            MoveFileExW(to.c_str(), (to + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        if (!CopyOver(Join(package, e.path), to) || !CopyOver(Join(package, e.path), Join(Join(target, L"pristine"), e.path)))
        { why = L"could not write " + to; return false; }
    }
    for (const wchar_t* f : { L"manifest.txt", L"tested-builds.txt", L"version.txt" })
        if (Exists(Join(package, f)) && !CopyOver(Join(package, f), Join(target, f))) { why = std::wstring(L"could not write ") + f; return false; }
    if (Exists(Join(package, L"launcher.cfg")) && !Exists(Join(target, L"launcher.cfg"))) CopyOver(Join(package, L"launcher.cfg"), Join(target, L"launcher.cfg"));
    if (Exists(Join(package, L"gthruster-options.txt"))) MergeOptions(Join(package, L"gthruster-options.txt"), Join(target, L"gthruster-options.txt"));
    return true;
}

inline void MergeOptions(const std::wstring& fromPackage, const std::wstring& user)
{
    if (!Exists(user)) { CopyOver(fromPackage, user); return; }
    auto mine = ReadOptions(user);
    bool added = false;
    for (auto& o : ReadOptions(fromPackage))
    {
        bool have = false;
        for (auto& m : mine) have |= m.key == o.key;
        if (!have) { mine.push_back(o); added = true; }
    }
    if (added) WriteOptions(user, mine);
}

// ---------------------------------------------------------------- the overlay (gthruster64.exe)

// launcher.cfg overlay=0 turns the overlay off; a file without the key means on.
inline bool OverlayEnabled(const std::vector<Option>& cfg)
{
    for (auto& o : cfg) if (o.key == "overlay") return o.on;
    return true;
}
// What the launcher starts next to the game: the overlay and F10 benchmarks for that process.
inline std::wstring CompanionCommand(const std::wstring& tool, unsigned long pid)
{
    return QuoteArg(tool) + L" companion --pid " + std::to_wstring(pid);
}
}  // namespace gtl
