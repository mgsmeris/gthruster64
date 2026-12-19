// Self test of the conformance harness.
//   1. A scenario of calls is run on a fake IFileSystem (hand-built 144/17 slot vtables) directly, and again through the
//      recording proxy; the results must be identical (the proxy is transparent).
//   2. The recorded trace is replayed against a fresh copy of the same fake: 0 differences.
//   3. The trace is replayed against a deliberately wrong fake (every mutation at once, and each mutation alone):
//      differences must be found, and each single mutation must be reported on its own slot.
//   4. Uncovered slots (integer arguments on the stack, double arguments, return values) go through the asm thunk with every
//      register intact and are recorded by slot number.
//   5. Trace file round trip and truncated-file handling.
#include "fstrace.h"
#include "fsreplay.h"
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace conform;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { ++g_fail; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---------------------------------------------------------------------------------------------------------------
// The fake. Same two-vptr shape as the stock object.
// ---------------------------------------------------------------------------------------------------------------
enum Mut {
    X_FileExists, X_Read, X_SizeHandle, X_Tell, X_OpenRead, X_Write, X_RelFull, X_FullRel, X_IsDir, X_Eof, X_ReadLine,
    X_FindNext, X_FindFirst, X_ReadFile, X_ReadFileEx, X_OpenExRes, X_ReadEx, X_LocalPath, X_PathType, X_FindIsDir,
    X_SizeName, X_FullRelEx, X_WriteFile, X_RemoveSP, X_Count
};
struct ExpectSlot { int mut; uint16_t code; };
static const ExpectSlot kExpect[] = {
    {X_FileExists, CODE_BASE | B_FileExists}, {X_Read, CODE_BASE | B_Read}, {X_SizeHandle, CODE_BASE | B_SizeHandle},
    {X_Tell, CODE_BASE | B_Tell}, {X_OpenRead, CODE_BASE | B_Open}, {X_Write, CODE_BASE | B_Write},
    {X_RelFull, M_RelativePathToFullPath}, {X_FullRel, M_FullPathToRelativePath}, {X_IsDir, M_IsDirectory},
    {X_Eof, M_EndOfFile}, {X_ReadLine, M_ReadLine}, {X_FindNext, M_FindNext}, {X_FindFirst, M_FindFirst},
    {X_ReadFile, CODE_BASE | B_ReadFile}, {X_ReadFileEx, M_ReadFileEx}, {X_OpenExRes, M_OpenEx}, {X_ReadEx, M_ReadEx},
    {X_LocalPath, M_GetLocalPath}, {X_PathType, M_RelativePathToFullPath}, {X_FindIsDir, M_FindIsDirectory},
    {X_SizeName, CODE_BASE | B_SizeName}, {X_FullRelEx, M_FullPathToRelativePathEx}, {X_WriteFile, CODE_BASE | B_WriteFile},
    {X_RemoveSP, M_RemoveSearchPath},
};

struct FileH { std::string* data; size_t pos; bool w; };
struct FindS { std::vector<std::pair<std::string, bool>> items; size_t i; };

struct Fake {
    void** vptrMain; void** vptrBase;   // must stay first
    unsigned long long mut;
    std::map<std::string, std::string> files;
    std::set<std::string> dirs;
    std::vector<std::string> paths;
    std::vector<FindS*> finds;
    bool m(int x) const { return (mut >> x) & 1; }
};
static Fake* FM(void* s) { return (Fake*)s; }
static Fake* FB(void* s) { return (Fake*)((char*)s - 8); }

static bool matchPrefix(const std::string& wild, std::string& prefix) {
    size_t k = wild.find('*');
    if (k == std::string::npos) return false;
    prefix = wild.substr(0, k);
    return true;
}

// ---- base interface ----
static int f_Read(void* s, void* out, int size, void* file) {
    Fake* f = FB(s); FileH* h = (FileH*)file;
    int n = (int)std::min<size_t>((size_t)size, h->data->size() - h->pos);
    memcpy(out, h->data->data() + h->pos, n); h->pos += n;
    if (f->m(X_Read) && n > 0) ((char*)out)[0] ^= 1;
    return n;
}
static int f_Write(void* s, const void* in, int size, void* file) {
    Fake* f = FB(s); FileH* h = (FileH*)file;
    if (h->pos + size > h->data->size()) h->data->resize(h->pos + size);
    memcpy(&(*h->data)[h->pos], in, size); h->pos += size;
    return f->m(X_Write) ? size - 1 : size;
}
static void* f_Open(void* s, const char* name, const char* opt, const char* pid) {
    (void)pid; Fake* f = FB(s);
    bool w = strpbrk(opt, "wa") != nullptr;
    if (w) { std::string& d = f->files[name]; if (opt[0] == 'w') d.clear(); return new FileH{&d, opt[0] == 'a' ? d.size() : 0, true}; }
    auto it = f->files.find(name);
    if (it == f->files.end() || f->m(X_OpenRead)) return nullptr;
    return new FileH{&it->second, 0, false};
}
static void f_Close(void*, void* file) { delete (FileH*)file; }
static void f_Seek(void*, void* file, int pos, int type) {
    FileH* h = (FileH*)file;
    long long b = type == 0 ? 0 : type == 1 ? (long long)h->pos : (long long)h->data->size();
    long long n = b + pos; if (n < 0) n = 0; if (n > (long long)h->data->size()) n = (long long)h->data->size();
    h->pos = (size_t)n;
}
static unsigned f_Tell(void* s, void* file) { return (unsigned)(((FileH*)file)->pos + (FB(s)->m(X_Tell) ? 1 : 0)); }
static unsigned f_SizeName(void* s, const char* name, const char*) {
    Fake* f = FB(s); auto it = f->files.find(name);
    return it == f->files.end() ? 0u : (unsigned)it->second.size() + (f->m(X_SizeName) ? 1 : 0);
}
static unsigned f_SizeHandle(void* s, void* file) { return (unsigned)((FileH*)file)->data->size() + (FB(s)->m(X_SizeHandle) ? 1 : 0); }
static bool f_FileExists(void* s, const char* name, const char*) {
    Fake* f = FB(s); bool e = f->files.count(name) != 0;
    return f->m(X_FileExists) ? !e : e;
}
static bool f_ReadFile(void* s, const char* name, const char*, UtlBuf* b, int nMax, int nStart, void*) {
    Fake* f = FB(s); auto it = f->files.find(name);
    if (it == f->files.end()) return false;
    int n = (int)it->second.size() - nStart; if (n < 0) n = 0; if (nMax > 0 && n > nMax) n = nMax;
    // like the stock DLL, the room is made through the buffer's own overflow function
    if (b->alloc - b->put < n && (!b->putOverflow(b, n) || b->alloc - b->put < n)) { b->error |= UtlBuf::kPutOverflow; return false; }
    memcpy(b->mem + b->put, it->second.data() + nStart, n);
    if (f->m(X_ReadFile) && n > 0) b->mem[b->put] ^= 0x40;
    b->put += n;
    if (b->put > b->maxPut) b->maxPut = b->put;
    return true;
}
static bool f_WriteFile(void* s, const char* name, const char*, UtlBuf* b) {
    Fake* f = FB(s); int n = b->tellMaxPut(); if (n < 0) n = 0;
    f->files[name].assign((const char*)b->mem, (size_t)n);
    return !f->m(X_WriteFile);
}

// ---- main interface ----
static void f_AddSearchPath(void* s, const char* path, const char*, int) { FM(s)->paths.push_back(path); }
static bool f_RemoveSearchPath(void* s, const char* path, const char*) {
    Fake* f = FM(s);
    for (size_t i = 0; i < f->paths.size(); ++i) if (f->paths[i] == path) { f->paths.erase(f->paths.begin() + i); return !f->m(X_RemoveSP); }
    return f->m(X_RemoveSP);
}
static const char* f_RelFull(void* s, const char* name, const char*, char* dest, int maxLen, int, unsigned* pt) {
    Fake* f = FM(s);
    if (!f->files.count(name) && !f->dirs.count(name)) return nullptr;
    snprintf(dest, (size_t)maxLen, f->m(X_RelFull) ? "D:/fake/%s" : "C:/fake/%s", name);
    if (pt) *pt = f->m(X_PathType) ? 2u : 1u;
    return dest;
}
static bool f_IsDirectory(void* s, const char* name, const char*) {
    Fake* f = FM(s); bool d = f->dirs.count(name) != 0; return f->m(X_IsDir) ? !d : d;
}
static bool f_EndOfFile(void* s, void* file) {
    FileH* h = (FileH*)file; bool e = h->pos >= h->data->size(); return FM(s)->m(X_Eof) ? !e : e;
}
static char* f_ReadLine(void* s, char* out, int maxChars, void* file) {
    FileH* h = (FileH*)file; int n = 0;
    if (h->pos >= h->data->size()) return nullptr;
    while (n < maxChars - 1 && h->pos < h->data->size()) {
        char c = (*h->data)[h->pos++]; out[n++] = c; if (c == '\n') break;
    }
    if (FM(s)->m(X_ReadLine) && n && out[n - 1] == '\n') --n;
    out[n] = 0; return out;
}
static const char* findStep(Fake* f, FindHandle* pHandle, const std::string& wild) {
    std::string prefix; if (!matchPrefix(wild, prefix)) return nullptr;
    FindS* fs = new FindS(); fs->i = 0;
    for (auto& kv : f->files) if (kv.first.compare(0, prefix.size(), prefix) == 0 && kv.first.find('/', prefix.size()) == std::string::npos)
        fs->items.push_back({kv.first.substr(prefix.size()), false});
    for (auto& d : f->dirs) if (d.compare(0, prefix.size(), prefix) == 0 && d.size() > prefix.size() && d.find('/', prefix.size()) == std::string::npos)
        fs->items.push_back({d.substr(prefix.size()), true});
    if (fs->items.empty()) { delete fs; return nullptr; }
    f->finds.push_back(fs); *pHandle = (FindHandle)f->finds.size();
    static std::string keep; keep = fs->items[0].first;
    if (f->m(X_FindFirst)) keep += "_";
    fs->i = 1; return keep.c_str();
}
static const char* f_FindFirst(void* s, const char* wild, FindHandle* h) { return findStep(FM(s), h, wild); }
static const char* f_FindFirstEx(void* s, const char* wild, const char*, FindHandle* h) { return findStep(FM(s), h, wild); }
static const char* f_FindNext(void* s, FindHandle h) {
    Fake* f = FM(s); FindS* fs = f->finds[(size_t)h - 1];
    if (f->m(X_FindNext)) ++fs->i;
    if (fs->i >= fs->items.size()) return nullptr;
    static std::string keep; keep = fs->items[fs->i++].first; return keep.c_str();
}
static bool f_FindIsDirectory(void* s, FindHandle h) {
    Fake* f = FM(s); FindS* fs = f->finds[(size_t)h - 1];
    bool d = fs->i > 0 && fs->items[fs->i - 1].second; return f->m(X_FindIsDir) ? !d : d;
}
static void f_FindClose(void* s, FindHandle h) { Fake* f = FM(s); delete f->finds[(size_t)h - 1]; f->finds[(size_t)h - 1] = nullptr; }
static const char* f_GetLocalPath(void* s, const char* name, char* dest, int maxLen) {
    Fake* f = FM(s); if (f->m(X_LocalPath)) return nullptr;
    if (!f->files.count(name)) return nullptr;
    snprintf(dest, (size_t)maxLen, "garrysmod/%s", name); return dest;
}
static bool relFull(Fake* f, const char* full, char* dest, int maxLen, bool ex) {
    static const char kP[] = "C:/fake/";
    if (strncmp(full, kP, sizeof kP - 1) != 0 || (f->m(ex ? X_FullRelEx : X_FullRel))) return false;
    snprintf(dest, (size_t)maxLen, "%s", full + sizeof kP - 1); return true;
}
static bool f_FullRel(void* s, const char* full, char* dest, int maxLen) { return relFull(FM(s), full, dest, maxLen, false); }
static bool f_FullRelEx(void* s, const char* full, const char*, char* dest, int maxLen) { return relFull(FM(s), full, dest, maxLen, true); }
static void* f_OpenEx(void* s, const char* name, const char* opt, unsigned, const char* pid, char** ppRes) {
    Fake* f = FM(s);
    void* h = f_Open((char*)s + 8, name, opt, pid);
    if (h && ppRes) { std::string r = std::string("C:/fake/") + name + (f->m(X_OpenExRes) ? "?" : ""); *ppRes = _strdup(r.c_str()); }
    return h;
}
static int f_ReadEx(void* s, void* out, int sizeDest, int size, void* file) {
    int n = f_Read((char*)s + 8, out, std::min(sizeDest, size), file);
    return FM(s)->m(X_ReadEx) && n > 0 ? n - 1 : n;
}
static int f_ReadFileEx(void* s, const char* name, const char*, void** ppBuf, bool nullTerm, bool, int nMax, int nStart, void*) {
    Fake* f = FM(s); auto it = f->files.find(name);
    if (it == f->files.end()) return 0;
    int n = (int)it->second.size() - nStart; if (n < 0) n = 0; if (nMax > 0 && n > nMax) n = nMax;
    char* b = (char*)malloc((size_t)n + 1);
    memcpy(b, it->second.data() + nStart, (size_t)n);
    b[n] = f->m(X_ReadFileEx) && nullTerm ? 'X' : 0;
    *ppBuf = b; return n;
}
// Fakes for slots the proxy does not cover; they exercise the forwarding thunk with stack, xmm and many integer arguments.
constexpr int kSlotIsSteam = 5;                 // gmod-filesystem.md 2.1
constexpr int kSlotExtractRootKeyName = 78;      // 5 arguments, the fifth on the stack
constexpr int kSlotGetWhitelistSpewFlags = 99;   // reused here as a (double, double) -> double probe
constexpr int kSlotSetWhitelistSpewFlags = 100;  // reused here as a 6 x int64 probe
static bool f_IsSteam(void*) { return true; }
static int f_Slot78(void*, int a, int b, int c, int d, int e) { return a + 2 * b + 3 * c + 4 * d + 5 * e; } // 5 args: 1 on stack, 2 more on the stack
static double f_Slot99(void*, double a, double b) { return a * 10 + b; }              // xmm0/xmm1
static long long f_Slot100(void*, long long a, long long b, long long c, long long d, long long e, long long g) { return a + b + c + d + e + g * 100; }
static int f_Unimpl(void*) { return 0; }

static void* g_vtMain[MAIN_SLOTS];
static void* g_vtBase[BASE_SLOTS];
static void initFakeVtables() {
    for (auto& p : g_vtMain) p = (void*)&f_Unimpl;
    for (auto& p : g_vtBase) p = (void*)&f_Unimpl;
    g_vtBase[B_Read] = (void*)&f_Read; g_vtBase[B_Write] = (void*)&f_Write; g_vtBase[B_Open] = (void*)&f_Open;
    g_vtBase[B_Close] = (void*)&f_Close; g_vtBase[B_Seek] = (void*)&f_Seek; g_vtBase[B_Tell] = (void*)&f_Tell;
    g_vtBase[B_SizeName] = (void*)&f_SizeName; g_vtBase[B_SizeHandle] = (void*)&f_SizeHandle;
    g_vtBase[B_FileExists] = (void*)&f_FileExists; g_vtBase[B_ReadFile] = (void*)&f_ReadFile; g_vtBase[B_WriteFile] = (void*)&f_WriteFile;
    g_vtMain[M_AddSearchPath] = (void*)&f_AddSearchPath; g_vtMain[M_RemoveSearchPath] = (void*)&f_RemoveSearchPath;
    g_vtMain[M_RelativePathToFullPath] = (void*)&f_RelFull; g_vtMain[M_IsDirectory] = (void*)&f_IsDirectory;
    g_vtMain[M_EndOfFile] = (void*)&f_EndOfFile; g_vtMain[M_ReadLine] = (void*)&f_ReadLine;
    g_vtMain[M_FindFirst] = (void*)&f_FindFirst; g_vtMain[M_FindNext] = (void*)&f_FindNext;
    g_vtMain[M_FindIsDirectory] = (void*)&f_FindIsDirectory; g_vtMain[M_FindClose] = (void*)&f_FindClose;
    g_vtMain[M_FindFirstEx] = (void*)&f_FindFirstEx; g_vtMain[M_GetLocalPath] = (void*)&f_GetLocalPath;
    g_vtMain[M_FullPathToRelativePath] = (void*)&f_FullRel; g_vtMain[M_FullPathToRelativePathEx] = (void*)&f_FullRelEx;
    g_vtMain[M_OpenEx] = (void*)&f_OpenEx; g_vtMain[M_ReadEx] = (void*)&f_ReadEx; g_vtMain[M_ReadFileEx] = (void*)&f_ReadFileEx;
    g_vtMain[kSlotIsSteam] = (void*)&f_IsSteam; g_vtMain[kSlotExtractRootKeyName] = (void*)&f_Slot78;
    g_vtMain[kSlotGetWhitelistSpewFlags] = (void*)&f_Slot99; g_vtMain[kSlotSetWhitelistSpewFlags] = (void*)&f_Slot100;
}
static Fake* makeFake(unsigned long long mut) {
    Fake* f = new Fake();
    f->vptrMain = g_vtMain; f->vptrBase = g_vtBase; f->mut = mut;
    f->files["cfg/a.txt"] = "hello world\nsecond line\nthird\n";
    std::string bin; for (int i = 0; i < 1000; ++i) bin += (char)(i * 7 + 3);
    f->files["maps/test.bsp"] = bin;
    f->files["cfg/b.txt"] = "b";
    f->dirs.insert("cfg"); f->dirs.insert("maps"); f->dirs.insert("cfg/sub");
    return f;
}

// ---------------------------------------------------------------------------------------------------------------
// The scenario. Returns a log of every result so a direct run and a proxied run can be compared.
// ---------------------------------------------------------------------------------------------------------------
struct Iface { void* m; void* b; };
static void logf(std::string& L, const char* fmt, ...) {
    char t[512]; va_list ap; va_start(ap, fmt); vsnprintf(t, sizeof t, fmt, ap); va_end(ap); L += t; L += '\n';
}
static const char* S(const char* s) { return s ? s : "(null)"; }
static std::string hexs(const void* p, int n) { std::string o; char t[4]; for (int i = 0; i < n; ++i) { snprintf(t, sizeof t, "%02x", ((const unsigned char*)p)[i]); o += t; } return o; }

static std::string scenario(Iface fs) {
    std::string L; void* M = fs.m; void* B = fs.b;
    vcall<void>(M, M_AddSearchPath, "C:/fake", "GAME", 1);
    vcall<void>(M, M_AddSearchPath, "C:/fake/extra", (const char*)nullptr, 0);
    logf(L, "exists %d %d", vcall<bool>(B, B_FileExists, "cfg/a.txt", "GAME"), vcall<bool>(B, B_FileExists, "nope.txt", (const char*)nullptr));
    logf(L, "isdir %d %d", vcall<bool>(M, M_IsDirectory, "cfg", "GAME"), vcall<bool>(M, M_IsDirectory, "cfg/a.txt", "GAME"));
    logf(L, "sizename %u %u", vcall<unsigned>(B, B_SizeName, "maps/test.bsp", "GAME"), vcall<unsigned>(B, B_SizeName, "nope", "GAME"));

    void* h = vcall<void*>(B, B_Open, "cfg/a.txt", "rb", "GAME");
    logf(L, "open %d", h != nullptr);
    char buf[64]; memset(buf, 0, sizeof buf);
    logf(L, "size %u", vcall<unsigned>(B, B_SizeHandle, h));
    int n = vcall<int>(B, B_Read, (void*)buf, 5, h); logf(L, "read %d %s tell %u", n, hexs(buf, n).c_str(), vcall<unsigned>(B, B_Tell, h));
    vcall<void>(B, B_Seek, h, 0, 0);
    n = vcall<int>(M, M_ReadEx, (void*)buf, 8, 8, h); logf(L, "readex %d %s", n, hexs(buf, n).c_str());
    vcall<void>(B, B_Seek, h, -7, 2);
    logf(L, "eof %d", vcall<bool>(M, M_EndOfFile, h));
    n = vcall<int>(B, B_Read, (void*)buf, 64, h); logf(L, "read-tail %d eof %d", n, vcall<bool>(M, M_EndOfFile, h));
    vcall<void>(B, B_Seek, h, 0, 0);
    for (int i = 0; i < 4; ++i) { char* r = vcall<char*>(M, M_ReadLine, buf, 64, h); logf(L, "line %s", r ? hexs(r, (int)strlen(r)).c_str() : "(null)"); }
    vcall<void>(B, B_Close, h);
    logf(L, "open-missing %d", vcall<void*>(B, B_Open, "missing.txt", "rb", "GAME") != nullptr);

    char* res = nullptr;
    void* h2 = vcall<void*>(M, M_OpenEx, "cfg/b.txt", "rb", 0u, "GAME", &res); logf(L, "openex %d %s", h2 != nullptr, S(res));
    vcall<void>(B, B_Close, h2);
    void* h3 = vcall<void*>(M, M_OpenEx, "cfg/b.txt", "rb", 0u, (const char*)nullptr, (char**)nullptr); logf(L, "openex2 %d", h3 != nullptr);
    vcall<void>(B, B_Close, h3);

    void* w = vcall<void*>(B, B_Open, "out/w.txt", "wb", "GAME");
    logf(L, "write %d", vcall<int>(B, B_Write, (const void*)"abcdef", 6, w));
    vcall<void>(B, B_Close, w);
    logf(L, "size-after-write %u", vcall<unsigned>(B, B_SizeName, "out/w.txt", "GAME"));

    char dest[128]; unsigned pt = 99;
    const char* r = vcall<const char*>(M, M_RelativePathToFullPath, "cfg/a.txt", "GAME", (char*)dest, 128, 0, &pt);
    logf(L, "relfull %s pt %u same %d", S(r), pt, r == dest);
    r = vcall<const char*>(M, M_RelativePathToFullPath, "nope", "GAME", (char*)dest, 128, 0, (unsigned*)nullptr); logf(L, "relfull-miss %s", S(r));
    logf(L, "fullrel %d %s", vcall<bool>(M, M_FullPathToRelativePath, "C:/fake/cfg/a.txt", (char*)dest, 128), dest);
    logf(L, "fullrel-miss %d", vcall<bool>(M, M_FullPathToRelativePath, "E:/other/x", (char*)dest, 128));
    logf(L, "fullrelex %d %s", vcall<bool>(M, M_FullPathToRelativePathEx, "C:/fake/maps/test.bsp", "GAME", (char*)dest, 128), dest);
    r = vcall<const char*>(M, M_GetLocalPath, "cfg/a.txt", (char*)dest, 128); logf(L, "local %s", S(r));

    FindHandle fh = kInvalidFindHandle; const char* e = vcall<const char*>(M, M_FindFirst, "cfg/*", &fh);
    logf(L, "findfirst %s", S(e));
    while (e) { logf(L, "  isdir %d", vcall<bool>(M, M_FindIsDirectory, fh)); e = vcall<const char*>(M, M_FindNext, fh); logf(L, "  next %s", S(e)); }
    vcall<void>(M, M_FindClose, fh);
    e = vcall<const char*>(M, M_FindFirstEx, "maps/*", "GAME", &fh); logf(L, "findfirstex %s", S(e));
    vcall<void>(M, M_FindClose, fh);
    e = vcall<const char*>(M, M_FindFirst, "empty/*", &fh); logf(L, "findfirst-none %s", S(e));

    // CUtlBuffer paths: a growable buffer that starts empty, one that has bytes already, a fixed one that fits and one that does not
    auto readInto = [&](const char* label, UtlBufHost& buffer, const char* file, int nMax, int nStart) {
        const bool ok = vcall<bool>(B, B_ReadFile, file, "GAME", static_cast<UtlBuf*>(&buffer), nMax, nStart, (void*)nullptr);
        logf(L, "%s %d put %d maxput %d error %d %s", label, ok, buffer.put, buffer.maxPut, buffer.error, hexs(buffer.mem, buffer.put).c_str());
    };
    UtlBufHost growing(0, {}, true);
    readInto("readfile-grow", growing, "cfg/a.txt", 0, 0);
    UtlBufHost filled(UtlBuf::kText, std::string(8, 'x'), true);
    filled.put = 8;
    readInto("readfile-append", filled, "maps/test.bsp", 300, 10);
    UtlBufHost fixed(0, std::string(256, '\0'), false);
    readInto("readfile-fixed", fixed, "cfg/a.txt", 0, 0);
    UtlBufHost part(0, std::string(100, '\0'), false);
    readInto("readfile-part", part, "cfg/a.txt", 5, 3);
    UtlBufHost tooSmall(0, std::string(10, '\0'), false);
    readInto("readfile-toosmall", tooSmall, "maps/test.bsp", 0, 0);
    UtlBufHost missing(0, {}, true);
    readInto("readfile-missing", missing, "nope.txt", 0, 0);
    UtlBufHost wb(UtlBuf::kText, "written by test", false);
    wb.put = 15;
    logf(L, "writefile %d", vcall<bool>(B, B_WriteFile, "out/wf.txt", "GAME", static_cast<UtlBuf*>(&wb)));
    logf(L, "size-wf %u", vcall<unsigned>(B, B_SizeName, "out/wf.txt", "GAME"));
    UtlBufHost back(0, {}, true);
    readInto("readfile-back", back, "out/wf.txt", 0, 0);
    void* pb = nullptr;
    int rn = vcall<int>(M, M_ReadFileEx, "cfg/b.txt", "GAME", &pb, true, false, 0, 0, (void*)nullptr);
    logf(L, "readfileex %d %s", rn, pb ? hexs(pb, rn + 1).c_str() : "(null)"); free(pb);
    pb = nullptr;
    rn = vcall<int>(M, M_ReadFileEx, "nope", "GAME", &pb, false, false, 0, 0, (void*)nullptr); logf(L, "readfileex-miss %d", rn);

    // uncovered slots: forwarded by the thunk, registers and stack untouched
    logf(L, "issteam %d", vcall<bool>(M, kSlotIsSteam));
    logf(L, "slot78 %d", vcall<int>(M, kSlotExtractRootKeyName, 1, 2, 3, 4, 5));
    logf(L, "slot99 %.3f", vcall<double>(M, kSlotGetWhitelistSpewFlags, 1.5, 2.5));
    logf(L, "slot100 %lld", vcall<long long>(M, kSlotSetWhitelistSpewFlags, 1LL, 2LL, 3LL, 4LL, 5LL, 6LL));
    logf(L, "removesp %d %d", vcall<bool>(M, M_RemoveSearchPath, "C:/fake", "GAME"), vcall<bool>(M, M_RemoveSearchPath, "C:/never", "GAME"));
    return L;
}

int main() {
    initFakeVtables();
    Writer w; w.openMemory();

    // 1. direct run on a fake, and the same run through the proxy on a second fresh fake
    Fake* direct = makeFake(0);
    std::string logDirect = scenario({&direct->vptrMain, &direct->vptrBase});
    Fake* real = makeFake(0);
    const auto px = createProxy(&real->vptrMain, &real->vptrBase, &w);
    std::string logProxy = scenario({px->mainIface(), px->baseIface()});
    CHECK(logDirect == logProxy, "proxied run differs from the direct run");
    if (logDirect != logProxy) printf("--- direct ---\n%s--- proxied ---\n%s", logDirect.c_str(), logProxy.c_str());
    CHECK(logDirect.find("slot78 55") != std::string::npos, "stack-argument slot result wrong: %s", logDirect.c_str());
    CHECK(logProxy.find("slot99 17.500") != std::string::npos, "xmm argument slot result wrong");
    CHECK(logProxy.find("slot100 615") != std::string::npos, "6 integer argument slot result wrong");

    Trace t;
    CHECK(t.parse(w.memory().data(), w.memory().size()), "parse own trace: %s", t.error.c_str());
    printf("trace: %zu records, %zu bytes\n", t.recs.size(), w.memory().size());
    CHECK(t.recs.size() > 60, "too few records: %zu", t.recs.size());
    bool saw5 = false, saw78 = false, saw99 = false, saw100 = false;
    for (const Rec& r : t.recs) {
        if (r.iface() == IFACE_MAIN && r.slot() == kSlotIsSteam && r.f.empty()) saw5 = true;
        if (r.iface() == IFACE_MAIN && r.slot() == kSlotExtractRootKeyName && r.f.empty()) saw78 = true;
        if (r.iface() == IFACE_MAIN && r.slot() == kSlotGetWhitelistSpewFlags && r.f.empty()) saw99 = true;
        if (r.iface() == IFACE_MAIN && r.slot() == kSlotSetWhitelistSpewFlags && r.f.empty()) saw100 = true;
    }
    CHECK(saw5 && saw78 && saw99 && saw100, "uncovered slots not recorded by number (%d %d %d %d)", saw5, saw78, saw99, saw100);
    CHECK(strcmp(codeName(CODE_BASE | B_ReadFile), "ReadFile") == 0 && strcmp(codeName(M_OpenEx), "OpenEx") == 0, "slot names");

    // 2. replay against a fresh identical fake
    {
        Fake* g = makeFake(0);
        ReplayResult rr = replay(t, &g->vptrMain, &g->vptrBase);
        for (auto& l : rr.lines) printf("  unexpected: %s\n", l.c_str());
        CHECK(rr.diffs == 0, "replay against identical fake: %zu differences", rr.diffs);
        CHECK(rr.replayed >= 55, "replayed only %zu records", rr.replayed);
        printf("replay vs identical fake: replayed %zu, skipped uncovered %zu, differences %zu\n", rr.replayed, rr.skippedUncovered, rr.diffs);
        // skip-writes mode must also be clean
        Fake* g2 = makeFake(0);
        ReplayOpts o; o.skipWrites = true;
        ReplayResult r2 = replay(t, &g2->vptrMain, &g2->vptrBase, o);
        // the skipped writes leave out/w.txt and out/wf.txt absent, so the two later Size(name) calls on them and the
        // ReadFile of out/wf.txt (ret, put and data) differ by design
        CHECK(r2.diffs == 5 && r2.skippedOther > 0, "skip-writes replay: %zu differences, %zu skipped", r2.diffs, r2.skippedOther);
        for (const std::string& line : r2.lines)
            CHECK(line.find("Size(name)") != std::string::npos || line.find("ReadFile") != std::string::npos, "unexpected difference: %s", line.c_str());
        CHECK(g2->files.count("out/w.txt") == 0, "skip-writes still wrote");
    }
    // 3a. deliberately wrong fake (all mutations)
    {
        Fake* g = makeFake((1ull << X_Count) - 1);
        ReplayOpts o; o.maxDiffs = 8;
        ReplayResult rr = replay(t, &g->vptrMain, &g->vptrBase, o);
        printf("replay vs wrong fake: %zu differences, first %zu:\n", rr.diffs, rr.lines.size());
        for (auto& l : rr.lines) printf("  DIFF %s\n", l.c_str());
        CHECK(rr.diffs >= 20, "wrong fake: only %zu differences", rr.diffs);
        CHECK(rr.lines.size() == 8, "diff line limit not applied");
    }
    // 3b. each mutation alone, reported on its own slot
    int detected = 0;
    for (const ExpectSlot& ex : kExpect) {
        Fake* g = makeFake(1ull << ex.mut);
        ReplayOpts o; o.maxDiffs = 1000;
        ReplayResult rr = replay(t, &g->vptrMain, &g->vptrBase, o);
        bool found = false;
        std::string want = std::string(" ") + codeName(ex.code) + ":";
        for (auto& l : rr.lines) if (l.find(want) != std::string::npos) { found = true; break; }
        CHECK(found, "mutation %d not reported on %s (%zu differences)", ex.mut, codeName(ex.code), rr.diffs);
        detected += found;
    }
    printf("single mutations detected on the right slot: %d of %zu\n", detected, sizeof kExpect / sizeof kExpect[0]);

    // 4. file round trip and truncation
    {
        const char* path = "conform_selftest.gtrace";
        Writer fw; CHECK(fw.openFile(path), "open trace file");
        Fake* f2 = makeFake(0); const auto p2 = createProxy(&f2->vptrMain, &f2->vptrBase, &fw);
        scenario({p2->mainIface(), p2->baseIface()});
        fw.close();
        Trace t2; CHECK(t2.loadFile(path), "load trace file: %s", t2.error.c_str());
        CHECK(t2.recs.size() == t.recs.size(), "file trace has %zu records, memory trace %zu", t2.recs.size(), t.recs.size());
        FILE* fp = fopen(path, "rb"); std::string fileBytes; char chunk[4096]; size_t got;
        while ((got = fread(chunk, 1, sizeof chunk, fp)) > 0) fileBytes.append(chunk, got);
        fclose(fp); remove(path);
        constexpr size_t kCutBytes = 3;
        Trace t3; CHECK(t3.parse(fileBytes.data(), fileBytes.size() - kCutBytes), "parse truncated trace");
        CHECK(t3.truncated && t3.recs.size() == t.recs.size() - 1, "truncated trace: %zu records, flag %d", t3.recs.size(), t3.truncated);
        Trace t4; CHECK(!t4.parse("NOTATRACE", 9), "bad magic accepted");
    }

    if (g_fail == 0) { printf("conform selftest: PASS\n"); return 0; }
    printf("conform selftest: FAIL (%d)\n", g_fail);
    return 1;
}
