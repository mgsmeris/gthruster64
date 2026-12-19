// Reads the files of a load before the game thread needs them.
//
// A map's load reads the same files each time (a public server: about 3 GB in 200,000
// reads). While a load runs, the file system's ReadFile, CreateFile and CloseHandle
// imports (filesystem_stdio) note which 256 KB blocks of which files are read, in order.
// The list is kept per map when the load completes. On the next load of that map two
// threads of this module read the same blocks in the same order and throw the data away:
// the blocks are then in the Windows file cache, and the game's own read, which is never
// changed, answered or delayed, finds them there. Contents come from Windows either way,
// so a list that is out of date, damaged or names missing files only costs a useless read.
//
// A map without a list gets its BSP read ahead when it is a loose file. The threads are not
// the engine's job workers: they block on the disk, and a blocked worker is one less for bones.
#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <share.h>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace readahead
{
constexpr size_t RvaReadFile = 0xAF040, RvaCreateFileA = 0xAF000, RvaCreateFileW = 0xAF260, RvaCloseHandle = 0xAF088;
constexpr uint32_t Block = 256 * 1024, Magic = 0x31415247;          // "GRA1"
constexpr size_t MaxFiles = 200000, MaxEntries = 400000;

struct Entry { uint32_t file, block; };
struct List { std::vector<std::wstring> files; std::vector<Entry> entries; };

// ---- recording -----------------------------------------------------------------------------
struct Recorder
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<bool> on{ false };
    std::unordered_map<HANDLE, uint32_t> handles;                    // open handle -> file
    std::unordered_map<std::wstring, uint32_t> index;
    std::vector<std::vector<uint64_t>> seen;                         // per file, one bit per block
    List list;
};
inline Recorder& Rec() { static Recorder r; return r; }              // in use until the process ends

constexpr uint32_t NoFile = 0xFFFFFFFF;

inline uint32_t FileIndex(Recorder& r, std::wstring name)
{
    auto it = r.index.find(name);
    if (it != r.index.end()) return it->second;
    if (r.list.files.size() >= MaxFiles) return NoFile;
    uint32_t i = static_cast<uint32_t>(r.list.files.size());
    r.list.files.push_back(name);
    r.seen.emplace_back();
    r.index.emplace(std::move(name), i);
    return i;
}

inline void NoteOpen(HANDLE h, const wchar_t* name)
{
    if (GetFileType(h) != FILE_TYPE_DISK) return;
    Recorder& r = Rec();
    AcquireSRWLockExclusive(&r.lock);
    if (r.on) r.handles[h] = FileIndex(r, name);
    ReleaseSRWLockExclusive(&r.lock);
}

inline void NoteClose(HANDLE h)
{
    Recorder& r = Rec();
    AcquireSRWLockExclusive(&r.lock);
    r.handles.erase(h);
    ReleaseSRWLockExclusive(&r.lock);
}

inline void NoteRead(HANDLE h, uint64_t offset, uint32_t size)
{
    if (!size) return;
    Recorder& r = Rec();
    AcquireSRWLockExclusive(&r.lock);
    if (r.on)
    {
        auto it = r.handles.find(h);
        if (it == r.handles.end())
        {
            // opened before the load (mounted packs): ask Windows once
            wchar_t name[1024];
            DWORD n = GetFileType(h) == FILE_TYPE_DISK ? GetFinalPathNameByHandleW(h, name, 1024, FILE_NAME_NORMALIZED) : 0;
            it = r.handles.emplace(h, n && n < 1024 ? FileIndex(r, name) : NoFile).first;
        }
        if (it->second != NoFile)
        {
            auto& bits = r.seen[it->second];
            uint64_t last = (offset + size - 1) / Block;
            if (last < (1u << 24))
            {
                if (bits.size() <= last / 64) bits.resize(last / 64 + 1);
                for (uint64_t b = offset / Block; b <= last; b++)
                    if (!(bits[b / 64] >> (b % 64) & 1) && r.list.entries.size() < MaxEntries)
                    {
                        bits[b / 64] |= 1ull << (b % 64);
                        r.list.entries.push_back({ it->second, static_cast<uint32_t>(b) });
                    }
            }
        }
    }
    ReleaseSRWLockExclusive(&r.lock);
}

inline void StartRecording()
{
    Recorder& r = Rec();
    AcquireSRWLockExclusive(&r.lock);
    r.handles.clear(); r.index.clear(); r.seen.clear(); r.list = {};
    r.on = true;
    ReleaseSRWLockExclusive(&r.lock);
}

inline List StopRecording()
{
    Recorder& r = Rec();
    AcquireSRWLockExclusive(&r.lock);
    r.on = false;
    List out = std::move(r.list);
    r.handles.clear(); r.index.clear(); r.seen.clear(); r.list = {};
    ReleaseSRWLockExclusive(&r.lock);
    return out;
}

// ---- the list on disk ----------------------------------------------------------------------
inline bool Save(const wchar_t* path, const List& l)
{
    std::wstring tmp = std::wstring(path) + L".tmp";
    FILE* f = _wfsopen(tmp.c_str(), L"wb", _SH_DENYWR);
    if (!f) return false;
    uint32_t head[3] = { Magic, static_cast<uint32_t>(l.files.size()), static_cast<uint32_t>(l.entries.size()) };
    fwrite(head, 4, 3, f);
    for (auto& n : l.files)
    {
        uint32_t len = static_cast<uint32_t>(n.size());
        fwrite(&len, 4, 1, f);
        fwrite(n.data(), 2, len, f);
    }
    fwrite(l.entries.data(), sizeof(Entry), l.entries.size(), f);
    bool ok = !ferror(f);
    ok = !fclose(f) && ok;
    if (ok && MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

// False for a missing or damaged file; l is then empty.
inline bool Load(const wchar_t* path, List& l)
{
    l = {};
    FILE* f = _wfsopen(path, L"rb", _SH_DENYNO);
    if (!f) return false;
    uint32_t head[3];
    bool ok = fread(head, 4, 3, f) == 3 && head[0] == Magic && head[1] <= MaxFiles && head[2] <= MaxEntries;
    for (uint32_t i = 0; ok && i < head[1]; i++)
    {
        uint32_t len;
        ok = fread(&len, 4, 1, f) == 1 && len && len < 1024;
        if (!ok) break;
        std::wstring n(len, L'\0');
        ok = fread(n.data(), 2, len, f) == len;
        l.files.push_back(std::move(n));
    }
    if (ok)
    {
        l.entries.resize(head[2]);
        ok = fread(l.entries.data(), sizeof(Entry), head[2], f) == head[2] && fgetc(f) == EOF;
        for (auto& e : l.entries) ok = ok && e.file < head[1];
    }
    fclose(f);
    if (!ok) l = {};
    return ok;
}

// ---- reading ahead -------------------------------------------------------------------------
struct Run
{
    List list;
    std::string map;
    std::atomic<size_t> next{ 0 };
    std::atomic<uint64_t> bytes{ 0 }, missing{ 0 };
    std::atomic<int> threads{ 0 };
};

inline std::atomic<bool> g_stop;                     // the load is over, or the module is leaving

// Leaves the memory alone when little is free: the cache then has nowhere to grow.
inline bool MemoryShort()
{
    MEMORYSTATUSEX m{ sizeof m };
    return GlobalMemoryStatusEx(&m) && m.ullAvailPhys < (1ull << 30);
}

// One reader. Files are opened shared for everything, so nobody else is refused because of it.
inline void ReadBlocks(Run& r)
{
    auto buf = static_cast<unsigned char*>(VirtualAlloc(nullptr, Block, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    HANDLE h = INVALID_HANDLE_VALUE;
    uint32_t open = NoFile;
    for (size_t n = 0; buf && !g_stop; n++)
    {
        size_t i = r.next.fetch_add(1);
        if (i >= r.list.entries.size() || (n % 64 == 0 && MemoryShort())) break;
        const Entry& e = r.list.entries[i];
        if (e.file != open)
        {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            h = CreateFileW(r.list.files[e.file].c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            open = e.file;
            if (h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_DISK) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }
            if (h == INVALID_HANDLE_VALUE) r.missing++;
        }
        if (h == INVALID_HANDLE_VALUE) continue;
        OVERLAPPED at{};
        uint64_t off = uint64_t(e.block) * Block;
        at.Offset = static_cast<DWORD>(off);
        at.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD got = 0;
        if (ReadFile(h, buf, Block, &got, &at)) r.bytes += got;
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
}

// ---- the running load ----------------------------------------------------------------------
inline wchar_t g_dir[MAX_PATH];                      // where the lists are, with a trailing backslash
inline wchar_t g_maps[MAX_PATH];                     // the game's maps folder, with a trailing backslash
inline char g_map[64];
inline std::atomic<Run*> g_run;
inline void (*g_log)(const char* fmt, ...);

// The map name as a file name: anything unusual becomes '_'.
inline std::wstring ListPath(const char* map)
{
    std::wstring p = g_dir;
    for (const char* c = map; *c; c++)
        p += static_cast<wchar_t>((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' ? *c : '_');
    return p + L".gra";
}

inline void Release(Run* r)
{
    if (--r->threads) return;
    if (g_log)
        g_log("read-ahead: %zu of %zu blocks, %.0f MB, %llu files missing", (std::min)(r->next.load(), r->list.entries.size()), r->list.entries.size(),
              r->bytes / 1048576.0, static_cast<unsigned long long>(r->missing));
    Run* mine = r;
    g_run.compare_exchange_strong(mine, nullptr);
    delete r;
}

inline DWORD WINAPI Second(LPVOID p)
{
    ReadBlocks(*static_cast<Run*>(p));
    Release(static_cast<Run*>(p));
    return 0;
}

inline DWORD WINAPI First(LPVOID p)
{
    auto r = static_cast<Run*>(p);
    const std::string& map = r->map;
    if (!Load(ListPath(map.c_str()).c_str(), r->list))
    {
        // first load of this map: its BSP, if it is a loose file
        std::wstring bsp = std::wstring(g_maps) + std::wstring(map.begin(), map.end()) + L".bsp";
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (map.find_first_of("/\\:.") == std::string::npos && GetFileAttributesExW(bsp.c_str(), GetFileExInfoStandard, &a))
        {
            r->list.files.push_back(bsp);
            uint64_t size = (uint64_t(a.nFileSizeHigh) << 32) + a.nFileSizeLow;
            for (uint32_t b = 0; uint64_t(b) * Block < size && b < MaxEntries; b++) r->list.entries.push_back({ 0, b });
        }
    }
    if (HANDLE t = CreateThread(nullptr, 0, Second, (r->threads++, r), 0, nullptr)) CloseHandle(t);
    else r->threads--;
    ReadBlocks(*r);
    Release(r);
    return 0;
}

// Game thread: the map of this load is known. Starts the readers and returns.
inline void Start(const char* map)
{
    strncpy_s(g_map, map, _TRUNCATE);
    StartRecording();
    if (g_run.load()) return;                        // the previous load's readers are still ending
    auto r = new Run;
    r->map = map;
    r->threads = 1;
    g_stop = false;
    g_run = r;
    if (HANDLE t = CreateThread(nullptr, 0, First, r, 0, nullptr)) CloseHandle(t);
    else { g_run = nullptr; delete r; }
}

// Keeps the newest lists only.
inline void Prune(int keep)
{
    struct F { FILETIME t; std::wstring n; };
    std::vector<F> v;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((std::wstring(g_dir) + L"*.gra").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do v.push_back({ d.ftLastWriteTime, d.cFileName }); while (FindNextFileW(h, &d));
    FindClose(h);
    while (static_cast<int>(v.size()) > keep)
    {
        size_t old = 0;
        for (size_t i = 1; i < v.size(); i++) if (CompareFileTime(&v[i].t, &v[old].t) < 0) old = i;
        DeleteFileW((std::wstring(g_dir) + v[old].n).c_str());
        v.erase(v.begin() + static_cast<ptrdiff_t>(old));
    }
}

struct Done { List list; std::wstring path; };
inline DWORD WINAPI Write(LPVOID p)
{
    auto d = static_cast<Done*>(p);
    CreateDirectoryW(std::wstring(g_dir, wcslen(g_dir) - 1).c_str(), nullptr);
    bool ok = Save(d->path.c_str(), d->list);
    if (g_log) g_log("read-ahead: list of %zu files, %zu blocks %s", d->list.files.size(), d->list.entries.size(), ok ? "saved" : "could not be saved");
    Prune(20);
    delete d;
    return 0;
}

// Game thread: the load is over. A completed load's list replaces the old one.
inline void End(bool complete)
{
    AcquireSRWLockShared(&Rec().lock);
    bool was = Rec().on;
    ReleaseSRWLockShared(&Rec().lock);
    if (!was) return;
    g_stop = true;
    auto d = new Done{ StopRecording(), ListPath(g_map) };
    if (!complete || d->list.entries.empty()) { delete d; return; }
    if (HANDLE t = CreateThread(nullptr, 0, Write, d, 0, nullptr)) CloseHandle(t);
    else delete d;
}

// ---- the swapped imports -------------------------------------------------------------------
inline decltype(&ReadFile) g_origRead;
inline decltype(&CreateFileA) g_origOpenA;
inline decltype(&CreateFileW) g_origOpenW;
inline decltype(&CloseHandle) g_origClose;

inline BOOL WINAPI HookRead(HANDLE h, LPVOID buf, DWORD size, LPDWORD got, LPOVERLAPPED ov)
{
    if (!Rec().on) return g_origRead(h, buf, size, got, ov);
    LARGE_INTEGER at{}, zero{};
    bool known = true;
    if (ov) { at.LowPart = ov->Offset; at.HighPart = static_cast<LONG>(ov->OffsetHigh); }
    else known = GetFileType(h) == FILE_TYPE_DISK && SetFilePointerEx(h, zero, &at, FILE_CURRENT);
    BOOL r = g_origRead(h, buf, size, got, ov);
    DWORD e = GetLastError();
    if (known && (r || e == ERROR_IO_PENDING)) NoteRead(h, static_cast<uint64_t>(at.QuadPart), size);
    SetLastError(e);
    return r;
}

inline HANDLE WINAPI HookOpenA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD how, DWORD flags, HANDLE like)
{
    HANDLE h = g_origOpenA(name, access, share, sa, how, flags, like);
    if (!Rec().on || h == INVALID_HANDLE_VALUE) return h;
    DWORD e = GetLastError();
    wchar_t w[1024];
    if (MultiByteToWideChar(CP_ACP, 0, name, -1, w, 1024)) NoteOpen(h, w);
    SetLastError(e);
    return h;
}

inline HANDLE WINAPI HookOpenW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD how, DWORD flags, HANDLE like)
{
    HANDLE h = g_origOpenW(name, access, share, sa, how, flags, like);
    if (!Rec().on || h == INVALID_HANDLE_VALUE) return h;
    DWORD e = GetLastError();
    if (wcslen(name) < 1024) NoteOpen(h, name);
    SetLastError(e);
    return h;
}

inline BOOL WINAPI HookClose(HANDLE h)
{
    if (Rec().on) NoteClose(h);                      // before the handle value can be given out again
    return g_origClose(h);
}

struct Slot { size_t rva; void* hook; void** orig; const char* name; };
inline const Slot Slots[4] = {
    { RvaReadFile, reinterpret_cast<void*>(&HookRead), reinterpret_cast<void**>(&g_origRead), "ReadFile" },
    { RvaCreateFileA, reinterpret_cast<void*>(&HookOpenA), reinterpret_cast<void**>(&g_origOpenA), "CreateFileA" },
    { RvaCreateFileW, reinterpret_cast<void*>(&HookOpenW), reinterpret_cast<void**>(&g_origOpenW), "CreateFileW" },
    { RvaCloseHandle, reinterpret_cast<void*>(&HookClose), reinterpret_cast<void**>(&g_origClose), "CloseHandle" },
};
inline unsigned char* g_fs;

inline bool Swap(void** at, void* value)
{
    DWORD old;
    if (!VirtualProtect(at, sizeof *at, PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(at, value);
    VirtualProtect(at, sizeof *at, old, &old);
    return true;
}

// nullptr when the four imports hold kernel32's functions.
inline const char* Check(unsigned char* fs)
{
    if (!fs) return "filesystem_stdio.dll not loaded";
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    for (auto& s : Slots)
        if (*reinterpret_cast<void**>(fs + s.rva) != reinterpret_cast<void*>(GetProcAddress(k, s.name)))
            return "file system imports differ from the known build (or are already hooked)";
    return nullptr;
}

inline void Remove()
{
    if (!g_fs) return;
    for (auto& s : Slots)
        if (*reinterpret_cast<void**>(g_fs + s.rva) == s.hook) Swap(reinterpret_cast<void**>(g_fs + s.rva), *s.orig);
    g_fs = nullptr;
    StopRecording();
    g_stop = true;
}

inline const char* Install(unsigned char* fs)
{
    if (const char* why = Check(fs)) return why;
    for (auto& s : Slots) *s.orig = *reinterpret_cast<void**>(fs + s.rva);
    g_fs = fs;
    for (auto& s : Slots)
        if (!Swap(reinterpret_cast<void**>(fs + s.rva), s.hook)) { Remove(); return "could not write an import"; }
    return nullptr;
}
}
