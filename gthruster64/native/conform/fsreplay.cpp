// conformtest.exe: replay a recorded filesystem trace against an IFileSystem implementation given as a DLL
// (the stock filesystem_stdio.dll or ours) and print the first differences. Loads the DLL outside the game.
//
//   conformtest --dll <filesystem_stdio.dll> --trace <file.gtrace> [--max-diffs N] [--skip-writes] [--init]
//   conformtest --dll <filesystem_stdio.dll> --probe       (what can be initialised outside the game)
//   conformtest --dll <filesystem_stdio.dll> --record <file.gtrace>   (record a smoke scenario through the proxy; writes two small files to a folder in %TEMP%)
//   conformtest --dump <file.gtrace>                       (list the records)
//
// Exit code: 0 = no differences, 1 = differences, 2 = could not run.
#include "fstrace.h"
#include "fsreplay.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

using namespace conform;

typedef void* (*CreateInterfaceFn)(const char* name, int* rc);

namespace {

// ---- SEH wrappers (kept free of C++ objects so __try is legal) ----
struct SehCtx { void* a; void* b; void* c; int ret; };
int sehRun(void (*fn)(SehCtx*), SehCtx* c) {
    __try { fn(c); return 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (int)GetExceptionCode(); }
}

void* nullFactory(const char*, int* rc) { if (rc) *rc = 1; return nullptr; }

void doConnect(SehCtx* c) { c->ret = vcall<bool>(c->a, M_Connect, (void*)&nullFactory); }
void doInit(SehCtx* c) { c->ret = (int)vcall<int>(c->a, M_Init); }
constexpr int kAddToTail = 1;   // SearchPathAdd_t PATH_ADD_TO_TAIL
constexpr const char* kScratchPathId = "CONFORM_SCRATCH";   // where the recorded scenario writes its files
void doAddSearchPath(SehCtx* c) { vcall<void>(c->a, M_AddSearchPath, (const char*)c->b, (const char*)c->c, kAddToTail); }
void doFileExists(SehCtx* c) { c->ret = vcall<bool>(c->a, B_FileExists, (const char*)c->b, (const char*)c->c); }
void doRelativePathToFullPath(SehCtx* c) {
    char resolved[1024];
    const char* r = vcall<const char*>(c->a, M_RelativePathToFullPath, (const char*)c->b, (const char*)c->c, resolved, (int)sizeof resolved, 0, (unsigned*)nullptr);
    c->ret = r ? 1 : 0;
}

std::string dirOf(const std::string& p) {
    size_t k = p.find_last_of("\\/");
    return k == std::string::npos ? "." : p.substr(0, k);
}

std::string fileOf(const std::string& p) {
    size_t k = p.find_last_of("\\/");
    return k == std::string::npos ? p : p.substr(k + 1);
}

struct Target {
    HMODULE mod = nullptr;
    void* fsMain = nullptr;
    void* fsBase = nullptr;
    std::string err;
};

bool loadTarget(const std::string& dll, Target& t) {
    std::string dir = dirOf(dll);
    SetDllDirectoryA(dir.c_str());
    t.mod = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!t.mod) { t.err = "LoadLibrary failed, error " + std::to_string(GetLastError()); return false; }
    auto ci = (CreateInterfaceFn)GetProcAddress(t.mod, "CreateInterface");
    if (!ci) { t.err = "no CreateInterface export"; return false; }
    int rc = 0;
    t.fsMain = ci("VFileSystem022", &rc);
    t.fsBase = ci("VBaseFileSystem011", &rc);
    if (!t.fsMain) { t.err = "CreateInterface(VFileSystem022) returned null"; return false; }
    if (!t.fsBase) t.fsBase = (char*)t.fsMain + 8;   // the stock object's VBaseFileSystem011 base sits 8 bytes in
    return true;
}

int cmdDump(const char* path) {
    Trace t;
    if (!t.loadFile(path)) { fprintf(stderr, "trace: %s\n", t.error.c_str()); return 2; }
    for (const Rec& r : t.recs) {
        printf("#%llu t%u %s%s(", (unsigned long long)r.seq, r.tid, (r.code & CODE_BASE) ? "base." : "", codeName(r.code));
        for (size_t i = 0; i < r.f.size(); ++i) {
            const Field& f = r.f[i];
            if (i) printf(", ");
            switch (f.tag) {
            case TAG_INT: printf("%lld", (long long)f.v); break;
            case TAG_HANDLE: printf("h%llx", (unsigned long long)f.v); break;
            case TAG_STR: printf("\"%s\"", detail::shorten(f.d, 60).c_str()); break;
            case TAG_NULL: printf("NULL"); break;
            case TAG_BYTES: printf("<%zu bytes>", f.d.size()); break;
            }
        }
        printf(")\n");
    }
    printf("%zu records%s\n", t.recs.size(), t.truncated ? " (last record truncated)" : "");
    return 0;
}

int cmdProbe(const std::string& dll) {
    Target t;
    printf("probe: %s\n", dll.c_str());
    if (!loadTarget(dll, t)) { printf("  load: FAILED: %s\n", t.err.c_str()); return 2; }
    printf("  load: ok, CreateInterface ok, VFileSystem022=%p VBaseFileSystem011=%p\n", t.fsMain, t.fsBase);
    SehCtx c{}; c.a = t.fsMain;
    int e = sehRun(doConnect, &c);
    printf("  Connect(factory that serves nothing): %s ret=%d\n", e ? "EXCEPTION" : "ok", e ? e : c.ret);
    e = sehRun(doInit, &c);
    printf("  Init(): %s ret=%d\n", e ? "EXCEPTION" : "ok", e ? e : c.ret);
    const std::string searchDir = dirOf(dll);
    const std::string probeFile = fileOf(dll);   // the DLL itself is a file known to exist there
    SehCtx addPath{}; addPath.a = t.fsMain; addPath.b = (void*)searchDir.c_str(); addPath.c = (void*)"MOD";
    e = sehRun(doAddSearchPath, &addPath);
    printf("  AddSearchPath(%s, MOD): %s\n", searchDir.c_str(), e ? "EXCEPTION" : "ok");
    SehCtx exists{}; exists.a = t.fsBase; exists.b = (void*)probeFile.c_str(); exists.c = (void*)"MOD";
    e = sehRun(doFileExists, &exists);
    printf("  FileExists(%s, MOD): %s ret=%d\n", probeFile.c_str(), e ? "EXCEPTION" : "ok", e ? e : exists.ret);
    SehCtx resolve{}; resolve.a = t.fsMain; resolve.b = (void*)probeFile.c_str(); resolve.c = (void*)"MOD";
    e = sehRun(doRelativePathToFullPath, &resolve);
    printf("  RelativePathToFullPath(%s, MOD): %s ret=%d\n", probeFile.c_str(), e ? "EXCEPTION" : "ok", e ? e : resolve.ret);
    return 0;
}

// ReadFile and WriteFile through CUtlBuffers the stock code can call the overflow functions of (UtlBufHost).
// A fixed buffer that is too small is left out: the stock DLL ends the process there.
void runBufferScenario(void* fsBase, const std::string& probeFile) {
    constexpr int kUnlimited = 0;
    constexpr int kProbeBytes = 4096;   // the first bytes of the DLL; its whole size would fill the trace
    constexpr int kPayloadBytes = 100;
    constexpr unsigned char kBinary = 0;
    const auto readInto = [&](UtlBufHost& buffer, const char* name, const char* pathId, int maxBytes, int startingByte) {
        vcall<bool>(fsBase, B_ReadFile, name, pathId, static_cast<UtlBuf*>(&buffer), maxBytes, startingByte, static_cast<void*>(nullptr));
    };
    const auto writeFrom = [&](UtlBufHost& buffer, const char* name) {
        vcall<bool>(fsBase, B_WriteFile, name, kScratchPathId, static_cast<UtlBuf*>(&buffer));
    };

    UtlBufHost growing(kBinary, {}, true);
    readInto(growing, probeFile.c_str(), "MOD", kProbeBytes, 0);
    UtlBufHost windowed(kBinary, {}, true);
    readInto(windowed, probeFile.c_str(), "MOD", 300, 16);
    UtlBufHost appending(kBinary, std::string(8, 'x'), true);
    appending.put = 8;
    readInto(appending, probeFile.c_str(), "MOD", kProbeBytes, 0);
    UtlBufHost text(UtlBuf::kText, {}, true);
    readInto(text, probeFile.c_str(), "MOD", 200, 0);
    UtlBufHost fixed(kBinary, std::string(kProbeBytes, '\0'), false);
    readInto(fixed, probeFile.c_str(), "MOD", kPayloadBytes, 0);
    UtlBufHost missing(kBinary, {}, true);
    readInto(missing, "no_such_file.bin", "MOD", kUnlimited, 0);

    std::string payload(kPayloadBytes, '\0');
    for (int i = 0; i < kPayloadBytes; ++i) payload[static_cast<size_t>(i)] = static_cast<char>(i * 7 + 3);
    UtlBufHost binaryOut(kBinary, payload, false);
    binaryOut.put = kPayloadBytes;
    writeFrom(binaryOut, "conform_write.bin");
    UtlBufHost textOut(UtlBuf::kText, "first line\nsecond line\n", false);
    textOut.put = static_cast<int>(textOut.alloc);
    writeFrom(textOut, "conform_write.txt");
    UtlBufHost binaryBack(kBinary, {}, true);
    readInto(binaryBack, "conform_write.bin", kScratchPathId, kUnlimited, 0);
    UtlBufHost textBack(UtlBuf::kText, {}, true);
    readInto(textBack, "conform_write.txt", kScratchPathId, kUnlimited, 0);
}

// Read-only calls on the DLL's own directory, so the trace can be recorded on any machine that has the DLL,
// then the buffer calls, which write two small files to `scratchDir`.
void runSmokeScenario(void* fsMain, void* fsBase, const std::string& searchDir, const std::string& probeFile, const std::string& scratchDir) {
    constexpr int kPathBufferChars = 1024;
    constexpr int kReadBytes = 64;
    constexpr int kSeekFromStart = 0;
    vcall<void>(fsMain, M_AddSearchPath, searchDir.c_str(), "MOD", kAddToTail);
    vcall<void>(fsMain, M_AddSearchPath, scratchDir.c_str(), kScratchPathId, kAddToTail);
    vcall<bool>(fsBase, B_FileExists, probeFile.c_str(), "MOD");
    vcall<bool>(fsBase, B_FileExists, "no_such_file.bin", "MOD");
    vcall<unsigned>(fsBase, B_SizeName, probeFile.c_str(), "MOD");
    void* file = vcall<void*>(fsBase, B_Open, probeFile.c_str(), "rb", "MOD");
    if (file) {
        char head[kReadBytes];
        vcall<unsigned>(fsBase, B_SizeHandle, file);
        vcall<int>(fsBase, B_Read, static_cast<void*>(head), kReadBytes, file);
        vcall<unsigned>(fsBase, B_Tell, file);
        vcall<void>(fsBase, B_Seek, file, kSeekFromStart, kSeekFromStart);
        vcall<int>(fsMain, M_ReadEx, static_cast<void*>(head), kReadBytes, kReadBytes, file);
        vcall<bool>(fsMain, M_EndOfFile, file);
        vcall<void>(fsBase, B_Close, file);
    }
    char resolved[kPathBufferChars];
    unsigned pathType = 0;
    vcall<const char*>(fsMain, M_RelativePathToFullPath, probeFile.c_str(), "MOD", resolved, kPathBufferChars, 0, &pathType);
    char relative[kPathBufferChars];
    vcall<bool>(fsMain, M_FullPathToRelativePath, resolved, relative, kPathBufferChars);
    vcall<bool>(fsMain, M_IsDirectory, "no_such_directory", "MOD");
    FindHandle findHandle = kInvalidFindHandle;
    for (const char* entry = vcall<const char*>(fsMain, M_FindFirst, "*.dll", &findHandle); entry;
         entry = vcall<const char*>(fsMain, M_FindNext, findHandle))
        vcall<bool>(fsMain, M_FindIsDirectory, findHandle);
    vcall<void>(fsMain, M_FindClose, findHandle);
    runBufferScenario(fsBase, probeFile);
    vcall<bool>(fsMain, M_IsSteam);
}

int cmdRecord(const std::string& dll, const char* tracePath) {
    Target target;
    if (!loadTarget(dll, target)) { fprintf(stderr, "target: %s\n", target.err.c_str()); return 2; }
    SehCtx init{}; init.a = target.fsMain;
    if (sehRun(doConnect, &init) || sehRun(doInit, &init)) { fprintf(stderr, "Connect/Init raised an exception\n"); return 2; }
    // The replay adds the same path, so it must exist and stay.
    const std::filesystem::path scratchDir = std::filesystem::temp_directory_path() / "gthruster64_conform";
    std::error_code created;
    std::filesystem::create_directories(scratchDir, created);
    if (created) { fprintf(stderr, "cannot create %s\n", scratchDir.string().c_str()); return 2; }
    Writer writer;
    if (!writer.openFile(tracePath)) { fprintf(stderr, "cannot write %s\n", tracePath); return 2; }
    const auto proxy = createProxy(target.fsMain, target.fsBase, &writer);
    runSmokeScenario(proxy->mainIface(), proxy->baseIface(), dirOf(dll), fileOf(dll), scratchDir.string());
    writer.close();
    printf("recorded %llu calls to %s\n", static_cast<unsigned long long>(writer.count()), tracePath);
    return 0;
}
int cmdReplay(const std::string& dll, const char* tracePath, const ReplayOpts& o, bool init) {
    Trace tr;
    if (!tr.loadFile(tracePath)) { fprintf(stderr, "trace: %s\n", tr.error.c_str()); return 2; }
    Target t;
    if (!loadTarget(dll, t)) { fprintf(stderr, "target: %s\n", t.err.c_str()); return 2; }
    if (init) {
        SehCtx c{}; c.a = t.fsMain;
        int e = sehRun(doConnect, &c);
        if (e) { fprintf(stderr, "Connect raised exception 0x%08x\n", e); return 2; }
        e = sehRun(doInit, &c);
        if (e) { fprintf(stderr, "Init raised exception 0x%08x\n", e); return 2; }
    }
    ReplayResult r = replay(tr, t.fsMain, t.fsBase, o);
    for (const std::string& l : r.lines) printf("DIFF %s\n", l.c_str());
    if (r.diffs > r.lines.size()) printf("... %zu more differences not shown\n", r.diffs - r.lines.size());
    printf("records %zu, replayed %zu, skipped (slot not covered) %zu, skipped (other) %zu, differences %zu\n",
           r.records, r.replayed, r.skippedUncovered, r.skippedOther, r.diffs);
    printf(r.diffs ? "FAIL\n" : "PASS\n");
    return r.diffs ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string dll, trace, dump, record;
    bool probe = false, init = false;
    ReplayOpts o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto val = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--dll") dll = val();
        else if (a == "--trace") trace = val();
        else if (a == "--dump") dump = val();
        else if (a == "--record") record = val();
        else if (a == "--max-diffs") o.maxDiffs = (size_t)atoi(val());
        else if (a == "--skip-writes") o.skipWrites = true;
        else if (a == "--init") init = true;
        else if (a == "--probe") probe = true;
        else { fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
    }
    if (!dump.empty()) return cmdDump(dump.c_str());
    if (!record.empty() && !dll.empty()) return cmdRecord(dll, record.c_str());
    if (dll.empty() || (!probe && trace.empty())) {
        fprintf(stderr, "usage: conformtest --dll <filesystem_stdio.dll> --trace <file> [--max-diffs N] [--skip-writes] [--init]\n"
                        "       conformtest --dll <filesystem_stdio.dll> --probe\n"
                        "       conformtest --dll <filesystem_stdio.dll> --record <file>\n"
                        "       conformtest --dump <file>\n");
        return 2;
    }
    return probe ? cmdProbe(dll) : cmdReplay(dll, trace.c_str(), o, init);
}
