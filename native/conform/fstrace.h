// Recording proxy for the stock VFileSystem022 / VBaseFileSystem011 objects.
//
//   conform::Proxy* p = conform::createProxy(realMain, realBase, &writer);
//   void* fsMain = p->mainIface();   // hand out instead of the real VFileSystem022 pointer
//   void* fsBase = p->baseIface();   // hand out instead of the real VBaseFileSystem011 pointer
//
// The proxy has the same two-vptr shape as the stock object (main vptr at +0, base vptr at +8), so a
// cast from IFileSystem* to IBaseFileSystem* in the caller keeps working.
// Every slot of both vtables is filled. Covered slots are typed functions here (forward with the same
// arguments, then record arguments and results). All other slots point at the jmp-style thunks in
// thunks.asm, which record the slot number and tail-jump to the real slot with all registers and
// stack arguments unchanged (so also variadic FPrintf and stack-passed arguments work).
//
// Include this header from exactly one translation unit per program (it defines
// conform_rec_simple, which thunks.asm calls), and link thunks.obj.
#pragma once
#include "trace.h"
#include "fsslots.h"
#include <cstddef>
#include <memory>

extern "C" {
extern void* const conform_thunks_main[conform::MAIN_SLOTS];
extern void* const conform_thunks_base[conform::BASE_SLOTS];
void conform_rec_simple(void* self, unsigned code);
}

namespace conform {

struct Proxy {
    void** vptrMain;     // +0
    void** vptrBase;     // +8   (the VBaseFileSystem011 interface pointer is &vptrBase)
    void* realMain;      // +16  real VFileSystem022 object
    void* realBase;      // +24  real VBaseFileSystem011 object
    Writer* w;           // +32
    void* mainIface() { return &vptrMain; }
    void* baseIface() { return &vptrBase; }
};
static_assert(offsetof(Proxy, realMain) == 16 && offsetof(Proxy, realBase) == 24,
              "thunks.asm loads the real object from [self+16]");

namespace px {

inline Proxy* fromMain(void* self) { return static_cast<Proxy*>(self); }
inline Proxy* fromBase(void* self) { return reinterpret_cast<Proxy*>(static_cast<char*>(self) - 8); }

// ---------------- base interface (VBaseFileSystem011) ----------------
// self = &proxy->vptrBase, so the real base object is at self+16 (== proxy->realBase)

inline int Read(void* self, void* out, int size, void* file) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    int r = vcall<int>(p->realBase, B_Read, out, size, file);
    Rec c(q, CODE_BASE | B_Read); c.h(file).i(size).i(r).b(out, clampLength(r, size)); p->w->commit(c);
    return r;
}
inline int Write(void* self, const void* in, int size, void* file) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    Rec c(q, CODE_BASE | B_Write); c.h(file).i(size).b(in, size_t(size > 0 ? size : 0));
    int r = vcall<int>(p->realBase, B_Write, in, size, file);
    c.i(r); p->w->commit(c);
    return r;
}
inline void* Open(void* self, const char* name, const char* opt, const char* pid) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    void* r = vcall<void*>(p->realBase, B_Open, name, opt, pid);
    Rec c(q, CODE_BASE | B_Open); c.s(name).s(opt).s(pid).h(r); p->w->commit(c);
    return r;
}
inline void Close(void* self, void* file) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    Rec c(q, CODE_BASE | B_Close); c.h(file); p->w->commit(c);   // recorded first: the handle is dead afterwards
    vcall<void>(p->realBase, B_Close, file);
}
inline void Seek(void* self, void* file, int pos, int type) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    vcall<void>(p->realBase, B_Seek, file, pos, type);
    Rec c(q, CODE_BASE | B_Seek); c.h(file).i(pos).i(type); p->w->commit(c);
}
inline unsigned Tell(void* self, void* file) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    unsigned r = vcall<unsigned>(p->realBase, B_Tell, file);
    Rec c(q, CODE_BASE | B_Tell); c.h(file).u(r); p->w->commit(c);
    return r;
}
inline unsigned SizeName(void* self, const char* name, const char* pid) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    unsigned r = vcall<unsigned>(p->realBase, B_SizeName, name, pid);
    Rec c(q, CODE_BASE | B_SizeName); c.s(name).s(pid).u(r); p->w->commit(c);
    return r;
}
inline unsigned SizeHandle(void* self, void* file) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    unsigned r = vcall<unsigned>(p->realBase, B_SizeHandle, file);
    Rec c(q, CODE_BASE | B_SizeHandle); c.h(file).u(r); p->w->commit(c);
    return r;
}
inline bool FileExists(void* self, const char* name, const char* pid) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realBase, B_FileExists, name, pid);
    Rec c(q, CODE_BASE | B_FileExists); c.s(name).s(pid).i(r); p->w->commit(c);
    return r;
}
typedef void* (*FSAllocFunc)(const char*, unsigned);
inline bool ReadFile(void* self, const char* name, const char* path, UtlBuf* buf, int nMax, int nStart, FSAllocFunc alloc) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    const int putBefore = buf->put;
    const unsigned char flagsBefore = buf->flags;
    const bool growable = buf->isGrowable();
    const int capacityBefore = buf->alloc;
    bool r = vcall<bool>(p->realBase, B_ReadFile, name, path, buf, nMax, nStart, alloc);
    int putAfter = buf->put;
    int n = (buf->mem && putAfter > putBefore) ? putAfter - putBefore : 0;
    Rec c(q, CODE_BASE | B_ReadFile);
    c.s(name).s(path).i(nMax).i(nStart).i(alloc != nullptr).i(flagsBefore).i(growable).i(capacityBefore).i(putBefore).i(r).i(putAfter)
     .b(buf->mem ? buf->mem + putBefore : nullptr, n);
    p->w->commit(c);
    return r;
}
inline bool WriteFile(void* self, const char* name, const char* path, UtlBuf* buf) {
    Proxy* p = fromBase(self); uint64_t q = p->w->begin();
    int len = buf->tellMaxPut(); if (len < 0 || !buf->mem) len = 0;
    Rec c(q, CODE_BASE | B_WriteFile);
    c.s(name).s(path).i(buf->flags).b(buf->mem, len);
    bool r = vcall<bool>(p->realBase, B_WriteFile, name, path, buf);
    c.i(r); p->w->commit(c);
    return r;
}

// ---------------- main interface (VFileSystem022) ----------------

inline void AddSearchPath(void* self, const char* path, const char* pid, int addType) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    vcall<void>(p->realMain, M_AddSearchPath, path, pid, addType);
    Rec c(q, M_AddSearchPath); c.s(path).s(pid).i(addType); p->w->commit(c);
}
inline bool RemoveSearchPath(void* self, const char* path, const char* pid) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realMain, M_RemoveSearchPath, path, pid);
    Rec c(q, M_RemoveSearchPath); c.s(path).s(pid).i(r); p->w->commit(c);
    return r;
}
inline const char* RelativePathToFullPath(void* self, const char* name, const char* pid, char* dest, int maxLen,
                                          int filter, unsigned* pType) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    const char* r = vcall<const char*>(p->realMain, M_RelativePathToFullPath, name, pid, dest, maxLen, filter, pType);
    Rec c(q, M_RelativePathToFullPath);
    c.s(name).s(pid).i(maxLen).i(filter).i(pType != nullptr).i(r == dest).s(r).u(pType ? *pType : 0);
    p->w->commit(c);
    return r;
}
inline bool IsDirectory(void* self, const char* name, const char* pid) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realMain, M_IsDirectory, name, pid);
    Rec c(q, M_IsDirectory); c.s(name).s(pid).i(r); p->w->commit(c);
    return r;
}
inline bool EndOfFile(void* self, void* file) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realMain, M_EndOfFile, file);
    Rec c(q, M_EndOfFile); c.h(file).i(r); p->w->commit(c);
    return r;
}
inline char* ReadLine(void* self, char* out, int maxChars, void* file) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    char* r = vcall<char*>(p->realMain, M_ReadLine, out, maxChars, file);
    Rec c(q, M_ReadLine); c.i(maxChars).h(file).s(r); p->w->commit(c);
    return r;
}
inline const char* FindFirst(void* self, const char* wild, FindHandle* pHandle) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    const char* r = vcall<const char*>(p->realMain, M_FindFirst, wild, pHandle);
    Rec c(q, M_FindFirst); c.s(wild).s(r).hv(pHandle ? *pHandle : kInvalidFindHandle); p->w->commit(c);
    return r;
}
inline const char* FindNext(void* self, FindHandle handle) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    const char* r = vcall<const char*>(p->realMain, M_FindNext, handle);
    Rec c(q, M_FindNext); c.hv(handle).s(r); p->w->commit(c);
    return r;
}
inline bool FindIsDirectory(void* self, FindHandle handle) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realMain, M_FindIsDirectory, handle);
    Rec c(q, M_FindIsDirectory); c.hv(handle).i(r); p->w->commit(c);
    return r;
}
inline void FindClose(void* self, FindHandle handle) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    Rec c(q, M_FindClose); c.hv(handle); p->w->commit(c);
    vcall<void>(p->realMain, M_FindClose, handle);
}
inline const char* FindFirstEx(void* self, const char* wild, const char* pid, FindHandle* pHandle) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    const char* r = vcall<const char*>(p->realMain, M_FindFirstEx, wild, pid, pHandle);
    Rec c(q, M_FindFirstEx); c.s(wild).s(pid).s(r).hv(pHandle ? *pHandle : kInvalidFindHandle); p->w->commit(c);
    return r;
}
inline const char* GetLocalPath(void* self, const char* name, char* dest, int maxLen) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    const char* r = vcall<const char*>(p->realMain, M_GetLocalPath, name, dest, maxLen);
    Rec c(q, M_GetLocalPath); c.s(name).i(maxLen).s(r); p->w->commit(c);
    return r;
}
inline bool FullPathToRelativePath(void* self, const char* full, char* dest, int maxLen) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realMain, M_FullPathToRelativePath, full, dest, maxLen);
    Rec c(q, M_FullPathToRelativePath); c.s(full).i(maxLen).i(r).s(r ? dest : nullptr); p->w->commit(c);
    return r;
}
inline bool FullPathToRelativePathEx(void* self, const char* full, const char* pid, char* dest, int maxLen) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    bool r = vcall<bool>(p->realMain, M_FullPathToRelativePathEx, full, pid, dest, maxLen);
    Rec c(q, M_FullPathToRelativePathEx); c.s(full).s(pid).i(maxLen).i(r).s(r ? dest : nullptr); p->w->commit(c);
    return r;
}
inline void* OpenEx(void* self, const char* name, const char* opt, unsigned flags, const char* pid, char** ppResolved) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    void* r = vcall<void*>(p->realMain, M_OpenEx, name, opt, flags, pid, ppResolved);
    Rec c(q, M_OpenEx);
    c.s(name).s(opt).u(flags).s(pid).i(ppResolved != nullptr).h(r).s(ppResolved ? *ppResolved : nullptr);
    p->w->commit(c);
    return r;
}
inline int ReadEx(void* self, void* out, int sizeDest, int size, void* file) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    int r = vcall<int>(p->realMain, M_ReadEx, out, sizeDest, size, file);
    Rec c(q, M_ReadEx); c.h(file).i(sizeDest).i(size).i(r).b(out, clampLength(r, sizeDest)); p->w->commit(c);
    return r;
}
inline int ReadFileEx(void* self, const char* name, const char* path, void** ppBuf, bool nullTerm, bool optimal,
                      int nMax, int nStart, FSAllocFunc alloc) {
    Proxy* p = fromMain(self); uint64_t q = p->w->begin();
    int r = vcall<int>(p->realMain, M_ReadFileEx, name, path, ppBuf, nullTerm, optimal, nMax, nStart, alloc);
    Rec c(q, M_ReadFileEx);
    c.s(name).s(path).i(nullTerm).i(optimal).i(nMax).i(nStart).i(alloc != nullptr).i(r)
     .b((ppBuf && r > 0) ? *ppBuf : nullptr, (ppBuf && r > 0) ? (size_t)r + (nullTerm ? 1 : 0) : 0);
    p->w->commit(c);
    return r;
}

} // namespace px

// The proxy's two vtables: the thunks, with the covered slots replaced by the typed functions above.
struct ProxyVtables {
    void* main[MAIN_SLOTS];
    void* base[BASE_SLOTS];

    ProxyVtables() {
        void** tm = main;
        void** tb = base;
        for (int i = 0; i < MAIN_SLOTS; ++i) tm[i] = conform_thunks_main[i];
        for (int i = 0; i < BASE_SLOTS; ++i) tb[i] = conform_thunks_base[i];
        using namespace px;
        tb[B_Read] = (void*)&Read;       tb[B_Write] = (void*)&Write;     tb[B_Open] = (void*)&Open;
        tb[B_Close] = (void*)&Close;     tb[B_Seek] = (void*)&Seek;       tb[B_Tell] = (void*)&Tell;
        tb[B_SizeName] = (void*)&SizeName; tb[B_SizeHandle] = (void*)&SizeHandle;
        tb[B_FileExists] = (void*)&FileExists; tb[B_ReadFile] = (void*)&ReadFile; tb[B_WriteFile] = (void*)&WriteFile;
        tm[M_AddSearchPath] = (void*)&AddSearchPath;   tm[M_RemoveSearchPath] = (void*)&RemoveSearchPath;
        tm[M_RelativePathToFullPath] = (void*)&RelativePathToFullPath;
        tm[M_IsDirectory] = (void*)&IsDirectory;       tm[M_EndOfFile] = (void*)&EndOfFile;
        tm[M_ReadLine] = (void*)&ReadLine;             tm[M_FindFirst] = (void*)&FindFirst;
        tm[M_FindNext] = (void*)&FindNext;             tm[M_FindIsDirectory] = (void*)&FindIsDirectory;
        tm[M_FindClose] = (void*)&FindClose;           tm[M_FindFirstEx] = (void*)&FindFirstEx;
        tm[M_GetLocalPath] = (void*)&GetLocalPath;     tm[M_FullPathToRelativePath] = (void*)&FullPathToRelativePath;
        tm[M_OpenEx] = (void*)&OpenEx;                 tm[M_ReadEx] = (void*)&ReadEx;
        tm[M_ReadFileEx] = (void*)&ReadFileEx;         tm[M_FullPathToRelativePathEx] = (void*)&FullPathToRelativePathEx;
    }
};

// The writer must outlive the proxy.
inline std::unique_ptr<Proxy> createProxy(void* realMain, void* realBase, Writer* w) {
    static ProxyVtables vtables;
    auto p = std::make_unique<Proxy>();
    p->vptrMain = vtables.main;
    p->vptrBase = vtables.base;
    p->realMain = realMain;
    p->realBase = realBase;
    p->w = w;
    return p;
}

} // namespace conform

// Called from thunks.asm for every uncovered slot: records the slot number only.
extern "C" void conform_rec_simple(void* self, unsigned code) {
    using namespace conform;
    Proxy* p = (code & CODE_BASE) ? px::fromBase(self) : px::fromMain(self);
    uint64_t q = p->w->begin();
    Rec c(q, (uint16_t)code);
    p->w->commit(c);
}
