// IK lock check for bone setup in client.dll (docs/bone-setup-design.md).
//
// A player model takes its animations from included models, and the list of its IK locks (what
// keeps hands and feet in place under autoplay sequences) is kept as (include, number). The
// list is built once per model. When the file of an include is replaced afterwards, as when a
// server's addon brings its own m_anm.mdl, the numbers point past the new file's locks and the
// "lock" is whatever bytes are there. CIKContext::AddAutoplayLocks (rva 185710) checks the IK
// chain number it reads, prints "Model has IK errors" and stops; SolveAutoplayLocks, a few calls
// later, uses the same number without a check and reads a bone index from far outside the model.
//
// The hook below sits at the entry of AddAutoplayLocks and checks the whole list first: each
// lock exists in the file it points to, its chain exists in the model, and the bones of that
// chain exist. A list that passes goes to the engine unchanged. Otherwise no lock is added, and
// the solver, which walks the added locks, has nothing to do: the model is animated without
// its autoplay IK locks. Both functions run inside SetupBones' model cache lock, on the game thread and
// on the bone workers, so the files cannot be replaced between the check and the use.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace ikguard
{
constexpr size_t RvaAdd = 0x185710, RvaCount = 0x2DFBD0, RvaLock = 0x2E1E40, RvaGroup = 0x2DFD20;
constexpr size_t RvaSolveLoop = 0x187CAA, RvaChainCheck = 0x185874;
// Code that fixes the layouts used below, compared with the installed file.
inline const unsigned char AddCode[] = { 0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0xF9, 0x48, 0x8B, 0x89, 0xF0, 0x10, 0x00, 0x00 };
inline const unsigned char CountCode[] = { 0x48, 0x8B, 0x41, 0x08, 0x48, 0x85, 0xC0, 0x75, 0x0A, 0x48, 0x8B, 0x01, 0x8B, 0x80, 0x40, 0x01, 0x00, 0x00, 0xC3,
    0x8B, 0x80, 0xE0, 0x00, 0x00, 0x00, 0xC3 };
inline const unsigned char LockCode[] = { 0x8B, 0xC2, 0x48, 0x89, 0x5C, 0x24, 0x30, 0x48, 0x8D, 0x1C, 0xC5, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x81, 0xD0, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0xCF, 0x8B, 0x14, 0x03 };                                                        // from 2E1E6F
inline const unsigned char GroupCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0xF2, 0x48, 0x8B, 0xD9 };
inline const unsigned char SolveLoopCode[] = { 0x39, 0x9F, 0x28, 0x11, 0x00, 0x00, 0x7E, 0x3D };   // cmp [rdi+1128h],ebx; jle: no added locks, no solving
inline const unsigned char ChainCheckCode[] = { 0x49, 0x8B, 0x12, 0x44, 0x3B, 0x8A, 0x1C, 0x01, 0x00, 0x00 };   // the check the solver lacks

constexpr size_t CtxHdr = 0x10F0;                                             // CIKContext: CStudioHdr*
constexpr size_t VmLocks = 0xD0, VmLockCount = 0xE0;                          // virtualmodel_t: { int group, index }[]
constexpr size_t HdrName = 0x0C, HdrBones = 0x9C, HdrChains = 0x11C, HdrChainIndex = 0x120, HdrLocks = 0x140, HdrLockIndex = 0x144;
constexpr size_t ChainSize = 16, ChainLinkIndex = 0x0C, LinkSize = 0x1C, LockSize = 0x20;

using AddFn = void (*)(char* ctx, void* pos, void* q);
using GroupFn = const char* (*)(const void* studio, int group);
inline AddFn g_orig;       // trampoline: the 5 moved bytes, then back to 185715
inline GroupFn g_group;    // CStudioHdr::GroupStudioHdr: the include's file as it is now
inline std::atomic<uint64_t> g_skipped;
inline std::atomic<int> g_named;   // 0 no model noted, 1 being written, 2 ready to log
inline char g_name[65];

inline int I32(const char* p, ptrdiff_t off) { int v; memcpy(&v, p + off, 4); return v; }

// False when any lock of the model's list leads outside its data.
inline bool ListValid(const char* studio)
{
    const char* hdr; memcpy(&hdr, studio, 8);
    const char* vm; memcpy(&vm, studio + 8, 8);
    int count = vm ? I32(vm, VmLockCount) : I32(hdr, HdrLocks);
    int chains = I32(hdr, HdrChains), bones = I32(hdr, HdrBones);
    if (count <= 0 || chains == 0) return true;   // the engine leaves these alone itself
    const char* list = nullptr;
    if (vm) memcpy(&list, vm + VmLocks, 8);
    for (int i = 0; i < count; i++)
    {
        const char* file = hdr; int index = i;
        if (vm)
        {
            file = g_group(studio, I32(list, 8 * ptrdiff_t(i)));
            index = I32(list, 8 * ptrdiff_t(i) + 4);
            if (!file || index < 0 || index >= I32(file, HdrLocks)) return false;
        }
        int chain = I32(file, I32(file, HdrLockIndex) + ptrdiff_t(LockSize) * index);
        if (chain < 0 || chain >= chains) return false;
        const char* c = hdr + I32(hdr, HdrChainIndex) + ptrdiff_t(ChainSize) * chain;
        const char* links = c + I32(c, ChainLinkIndex);
        int end = I32(links, 2 * LinkSize);
        if (end < 0 || end >= bones) continue;    // the engine skips this lock in both functions
        for (int k = 0; k < 2; k++)
        {
            int bone = I32(links, k * ptrdiff_t(LinkSize));
            if (bone < 0 || bone >= bones) return false;
        }
    }
    return true;
}

inline void HookAdd(char* ctx, void* pos, void* q)
{
    const char* studio; memcpy(&studio, ctx + CtxHdr, 8);
    if (ListValid(studio)) { g_orig(ctx, pos, q); return; }
    g_skipped++;
    int none = 0;
    if (g_named.load(std::memory_order_relaxed) == 0 && g_named.compare_exchange_strong(none, 1))
    {
        const char* hdr; memcpy(&hdr, studio, 8);
        memcpy(g_name, hdr + HdrName, 64); g_name[64] = 0;
        g_named.store(2, std::memory_order_release);
    }
}

// nullptr when all sites are the known build, else why not.
inline const char* CheckSites(const unsigned char* cl)
{
    if (memcmp(cl + RvaAdd, AddCode, sizeof AddCode)) return "AddAutoplayLocks differs from the known build (or is already hooked)";
    if (memcmp(cl + RvaChainCheck, ChainCheckCode, sizeof ChainCheckCode)) return "the chain check in AddAutoplayLocks differs from the known build";
    if (memcmp(cl + RvaSolveLoop, SolveLoopCode, sizeof SolveLoopCode)) return "SolveAutoplayLocks differs from the known build";
    if (memcmp(cl + RvaCount, CountCode, sizeof CountCode) || memcmp(cl + RvaLock + 0x2F, LockCode, sizeof LockCode) || memcmp(cl + RvaGroup, GroupCode, sizeof GroupCode))
        return "the model lock lookup differs from the known build";
    return nullptr;
}

inline bool Write(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

// Builds the jump stub and the trampoline in mem (48 bytes, within 2 GB of cl), then points
// the function's entry at the hook.
inline bool HookSite(unsigned char* cl, unsigned char* mem)
{
    g_group = reinterpret_cast<GroupFn>(cl + RvaGroup);
    unsigned char* tramp = mem + 16;   // mov [rsp+18h],r8; jmp [rip] -> 185715
    memcpy(tramp, AddCode, 5);
    tramp[5] = 0xFF; tramp[6] = 0x25; memset(tramp + 7, 0, 4);
    void* rest = cl + RvaAdd + 5; memcpy(tramp + 11, &rest, 8);
    g_orig = reinterpret_cast<AddFn>(tramp);
    mem[0] = 0xFF; mem[1] = 0x25; memset(mem + 2, 0, 4);   // jmp [rip] -> HookAdd
    void* fn = reinterpret_cast<void*>(&HookAdd); memcpy(mem + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 48);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (cl + RvaAdd + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(cl + RvaAdd, jmp, 5);
}

inline bool Unhook(unsigned char* cl) { return Write(cl + RvaAdd, AddCode, 5); }
}
