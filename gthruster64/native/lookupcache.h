// "Not on disk" cache for the game's file system (filesystem_stdio.dll).
//
// The engine resolves a relative file name by trying every loose search-path folder in
// turn, and each try is one or two failed CreateFile calls (docs/filesystem.md). Nothing
// remembers that a file is not there, so a missing file costs the full walk every time.
//
// This keeps a listing per folder (one FindFirstFile pass, lower-cased names) and answers
// only one question: "is this absolute path certainly not on disk?". A folder that does
// not exist is remembered too, so everything below it is answered without a system call.
// A positive answer is never given: when the file may exist the caller runs the original
// code. Listings expire after TtlMs, which bounds how long a file created behind the
// game's back (Steam, the user copying files) can stay invisible.
#pragma once
#include <windows.h>
#include <atomic>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace lookupcache
{
constexpr ULONGLONG TtlMs = 10000;

struct Dir
{
    bool exists = false;
    ULONGLONG listedAt = 0;
    std::unordered_set<std::string> names;
};

inline SRWLOCK g_lock = SRWLOCK_INIT;
inline std::unordered_map<std::string, Dir> g_dirs;
inline std::string g_root;                       // lower-case, backslashes, no trailing slash
inline std::atomic<uint64_t> g_asked, g_absent, g_listings, g_bypassed;

inline void SetRoot(const char* root)
{
    AcquireSRWLockExclusive(&g_lock);
    g_root.clear();
    for (const char* p = root; *p; p++) g_root += *p == '/' ? '\\' : static_cast<char>(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    while (!g_root.empty() && g_root.back() == '\\') g_root.pop_back();
    g_dirs.clear();
    ReleaseSRWLockExclusive(&g_lock);
}

// Folders the game or its Lua writes to while running are never cached.
inline bool VolatileSegment(const char* s, size_t n)
{
    static const char* const names[] = { "data", "download", "downloads", "cache", "cfg", "lua", "screenshots", "saves", "demos", "temp", "settings" };
    for (const char* name : names) if (strlen(name) == n && !memcmp(s, name, n)) return true;
    return false;
}

// Lower-case, backslashes. False (= do not use the cache) for anything unusual.
inline bool Normalize(const char* path, std::string& out)
{
    if (!path) return false;
    size_t n = strlen(path);
    if (n < 4 || n > 259 || path[1] != ':') return false;
    out.resize(n);
    size_t seg = 0;
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = static_cast<unsigned char>(path[i]);
        if (c < 32 || c > 126 || c == '~' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
        if (c == '/') c = '\\';
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c == ':' && i != 1) return false;
        if (c == '\\')
        {
            if (i > 2)
            {
                if (i == seg) return false;                                   // empty segment
                char last = out[i - 1];
                if (last == '.' || last == ' ') return false;                 // "." "..", trailing dot/space
                if (i > g_root.size() && VolatileSegment(out.data() + seg, i - seg)) return false;
            }
            seg = i + 1;
        }
        out[i] = static_cast<char>(c);
    }
    if (seg >= n) return false;                                               // ends with a separator
    if (out[n - 1] == '.' || out[n - 1] == ' ') return false;
    if (g_root.empty() || n <= g_root.size() + 1 || out.compare(0, g_root.size(), g_root) != 0 || out[g_root.size()] != '\\') return false;
    return true;
}

inline Dir* List(const std::string& dir, ULONGLONG now);

// With g_lock held exclusively. nullptr: unknown, ask the system.
inline Dir* GetDir(const std::string& dir, ULONGLONG now)
{
    auto it = g_dirs.find(dir);
    if (it != g_dirs.end() && now - it->second.listedAt < TtlMs) return &it->second;
    if (dir.size() > g_root.size())
    {
        size_t cut = dir.rfind('\\');
        Dir* parent = GetDir(dir.substr(0, cut), now);
        if (!parent) return nullptr;
        if (!parent->exists || !parent->names.count(dir.substr(cut + 1)))
        {
            Dir& d = g_dirs[dir];
            d.exists = false; d.listedAt = now; d.names.clear();
            return &d;
        }
    }
    return List(dir, now);
}

inline Dir* List(const std::string& dir, ULONGLONG now)
{
    std::wstring pattern(dir.begin(), dir.end());
    pattern += L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    g_listings.fetch_add(1, std::memory_order_relaxed);
    if (h == INVALID_HANDLE_VALUE)
    {
        DWORD e = GetLastError();
        if (e != ERROR_PATH_NOT_FOUND && e != ERROR_FILE_NOT_FOUND) return nullptr;   // access denied etc: unknown
        Dir& d = g_dirs[dir];
        d.exists = false; d.listedAt = now; d.names.clear();
        return &d;
    }
    Dir& d = g_dirs[dir];
    d.exists = true; d.listedAt = now; d.names.clear();
    do
    {
        std::string name;
        bool ascii = true;
        for (const wchar_t* p = fd.cFileName; *p; p++)
        {
            if (*p > 126) { ascii = false; break; }   // can never match an ASCII query
            name += static_cast<char>(*p >= L'A' && *p <= L'Z' ? *p + 32 : *p);
        }
        if (ascii) d.names.insert(std::move(name));
    } while (FindNextFileW(h, &fd));
    bool complete = GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    if (!complete) { g_dirs.erase(dir); return nullptr; }
    return &d;
}

// True only when the path is certainly not on disk.
inline bool Absent(const char* path)
{
    std::string p;
    g_asked.fetch_add(1, std::memory_order_relaxed);
    if (!Normalize(path, p)) { g_bypassed.fetch_add(1, std::memory_order_relaxed); return false; }
    size_t cut = p.rfind('\\');
    std::string dir = p.substr(0, cut), leaf = p.substr(cut + 1);
    ULONGLONG now = GetTickCount64();
    bool absent = false, known = false;
    AcquireSRWLockShared(&g_lock);
    auto it = g_dirs.find(dir);
    if (it != g_dirs.end() && now - it->second.listedAt < TtlMs) { known = true; absent = !it->second.exists || !it->second.names.count(leaf); }
    ReleaseSRWLockShared(&g_lock);
    if (!known)
    {
        AcquireSRWLockExclusive(&g_lock);
        if (Dir* d = GetDir(dir, now)) absent = !d->exists || !d->names.count(leaf);
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (absent) g_absent.fetch_add(1, std::memory_order_relaxed);
    return absent;
}

// The game is about to create, write, rename or delete this path: forget the folder and
// every folder above it (one of them may have been remembered as missing).
inline void Forget(const char* path)
{
    std::string p;
    if (!path) return;
    for (const char* c = path; *c; c++) p += *c == '/' ? '\\' : static_cast<char>(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
    AcquireSRWLockExclusive(&g_lock);
    if (!g_dirs.empty())
        for (size_t cut = p.rfind('\\'); cut != std::string::npos && cut > 2; cut = p.rfind('\\', cut - 1))
        {
            g_dirs.erase(p.substr(0, cut));
            if (cut <= g_root.size()) break;
        }
    ReleaseSRWLockExclusive(&g_lock);
}

// A rename or a new folder puts a name on disk without a write-mode open, and the hook
// sees only a relative name. Both are rare, so every listing is dropped.
inline std::atomic<uint64_t> g_dropped;
inline void ForgetAll()
{
    AcquireSRWLockExclusive(&g_lock);
    g_dirs.clear();
    ReleaseSRWLockExclusive(&g_lock);
    g_dropped.fetch_add(1, std::memory_order_relaxed);
}

// ---- hooks: CFileSystem_Stdio main vtable, slot 125 FS_fopen and slot 138 FS_stat ------------
using FopenFn = void* (*)(void*, const char*, const char*, unsigned, long long*);
using StatFn = int (*)(void*, const char*, void*, bool*);
inline FopenFn g_origFopen;
inline StatFn g_origStat;

inline void* HookFopen(void* self, const char* path, const char* mode, unsigned flags, long long* size)
{
    bool write = false;
    for (const char* m = mode; m && *m; m++) if (*m == 'w' || *m == 'a' || *m == '+') write = true;
    if (write || !mode) Forget(path);
    else if (Absent(path)) return nullptr;
    return g_origFopen(self, path, mode, flags, size);
}

inline int HookStat(void* self, const char* path, void* buf, bool* fromSteamCache)
{
    if (path && buf && Absent(path))
    {
        if (fromSteamCache) *fromSteamCache = false;   // what the original does on failure
        memset(buf, 0, 0x30);
        return -1;
    }
    return g_origStat(self, path, buf, fromSteamCache);
}

// IFileSystem slots 16 RenameFile and 17 CreateDirHierarchy (same vtable).
using RenameFn = bool (*)(void*, const char*, const char*, const char*);
using MkdirFn = void (*)(void*, const char*, const char*);
inline RenameFn g_origRename;
inline MkdirFn g_origMkdir;

inline bool HookRename(void* self, const char* from, const char* to, const char* pathId)
{
    bool ok = g_origRename(self, from, to, pathId);
    ForgetAll();
    return ok;
}

inline void HookMkdir(void* self, const char* path, const char* pathId)
{
    g_origMkdir(self, path, pathId);
    ForgetAll();
}
}
