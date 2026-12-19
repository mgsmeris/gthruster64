// Threaded bone setup for client.dll, with GMod's Lua guard closed on the worker.
//
// C_BaseAnimating::SetupBones (rva 1A5A60) lists an entity for the threaded pass only when
// it has no Lua bone callback (count at entity+167Ch), no bone manipulator (vtable +800h
// returns null) and no move parent (docs/engine-study.md finding 6). The worker item
// (rva 1A6340) re-checks only the move parent, so a callback or manipulator added between
// listing and the pass would run Lua on a worker. The hook below re-checks both on the
// worker and leaves such an entity to the game thread, which sets up its bones on demand.
// The same goes for an entity whose model data is not attached yet (a worker would load the
// file) or whose bone array has another size than its model: SetupBones writes one matrix per
// bone of the model. The game thread waits while the pass runs, so nothing the hook checked
// changes before it is used (docs/bone-setup-design.md).
//
// ThreadedBoneSetup (rva 1A7560) copies cl_threaded_bone_setup into its flag every frame
// ("test eax,eax; ...; setne [93D846h]"); the threaded_bones option rewrites that test to
// "or al,1" so the pass always runs. Installed in that order, removed in reverse.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace bones
{
constexpr size_t RvaWorker = 0x1A6340, RvaWorkerResume = 0x1A6347, RvaFlagTest = 0x1A758F;
constexpr size_t OffCallbacks = 0x167C, SlotManipulator = 0x800;
constexpr size_t OffBoneCount = 0x1A88, OffStudio = 0x1AF0, HdrBones = 0x9C;   // m_CachedBoneData.Count(), CStudioHdr*, studiohdr_t::numbones
constexpr size_t RvaBoneCountRead = 0x1A5D1E, RvaStudioRead = 0x1A5DCD, RvaHdrBonesRead = 0x1A5E01;
inline const unsigned char BoneCountCode[] = { 0x41, 0x83, 0xBE, 0x80, 0x1A, 0x00, 0x00, 0x10 };   // cmp [r14+1A80h],10h (r14 = entity+8)
inline const unsigned char StudioCode[] = { 0x4D, 0x8B, 0xA7, 0xF0, 0x1A, 0x00, 0x00 };            // mov r12,[r15+1AF0h]
inline const unsigned char HdrBonesCode[] = { 0x49, 0x8B, 0x04, 0x24, 0x39, 0xA8, 0x9C, 0x00, 0x00, 0x00 };   // mov rax,[r12]; cmp [rax+9Ch],ebp
inline const unsigned char WorkerCode[] = { 0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0x01, 0x41, 0x8B, 0x88, 0x0C, 0x02, 0x00, 0x00 };
inline const unsigned char FlagCode[] = { 0x8B, 0x40, 0x58, 0x85, 0xC0, 0x48, 0x89, 0x7C, 0x24, 0x60, 0x0F, 0x95, 0x05 };   // from 1A758C
inline const unsigned char FlagNew[2] = { 0x0C, 0x01 };                                                                  // or al,1

using WorkerFn = void (*)(void** item);
inline WorkerFn g_origWorker;                 // trampoline: the 7 moved bytes, then back to 1A6347
inline std::atomic<uint64_t> g_threaded, g_leftToGame;

// The model is attached and its bone array has the model's size.
inline bool ModelReady(const char* ent)
{
    auto studio = *reinterpret_cast<const char* const* const*>(ent + OffStudio);
    return studio && *studio && *reinterpret_cast<const int*>(*studio + HdrBones) == *reinterpret_cast<const int*>(ent + OffBoneCount);
}

inline bool NeedsGameThread(char* ent)
{
    if (!ModelReady(ent)) return true;
    if (*reinterpret_cast<int*>(ent + OffCallbacks) != 0) return true;   // Lua BuildBonePositions callbacks
    auto manip = reinterpret_cast<void* (*)(void*, int)>((*reinterpret_cast<void***>(ent))[SlotManipulator / 8]);
    return manip(ent, 0) != nullptr;                                      // bone manipulator present
}

inline void HookWorker(void** item)
{
    char* ent = static_cast<char*>(*item);
    if (NeedsGameThread(ent)) { g_leftToGame++; return; }
    g_threaded++;
    g_origWorker(item);
}

// nullptr when both sites are the known build, else why not.
inline const char* CheckSites(const unsigned char* cl)
{
    if (memcmp(cl + RvaWorker, WorkerCode, sizeof WorkerCode)) return "bone worker differs from the known build (or is already hooked)";
    if (memcmp(cl + RvaFlagTest - 3, FlagCode, sizeof FlagCode)) return "threaded bone switch differs from the known build (or is already rewritten)";
    if (memcmp(cl + RvaBoneCountRead, BoneCountCode, sizeof BoneCountCode) || memcmp(cl + RvaStudioRead, StudioCode, sizeof StudioCode) || memcmp(cl + RvaHdrBonesRead, HdrBonesCode, sizeof HdrBonesCode))
        return "SetupBones differs from the known build";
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

// Builds the trampoline and the jump stub in mem (32 bytes, within 2 GB of cl), then
// points the worker at the hook. The threaded pass is still off at this point.
inline bool HookWorkerSite(unsigned char* cl, unsigned char* mem)
{
    unsigned char* tramp = mem;                       // sub rsp,38h; mov r8,[rcx]; jmp [rip] -> 1A6347
    memcpy(tramp, WorkerCode, 7);
    tramp[7] = 0xFF; tramp[8] = 0x25; memset(tramp + 9, 0, 4);
    void* resume = cl + RvaWorkerResume; memcpy(tramp + 13, &resume, 8);
    unsigned char* stub = mem + 24;                   // jmp [rip] -> HookWorker (an absolute jump, 14 bytes)
    stub[0] = 0xFF; stub[1] = 0x25; memset(stub + 2, 0, 4);
    void* hook = reinterpret_cast<void*>(&HookWorker); memcpy(stub + 6, &hook, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 40);
    g_origWorker = reinterpret_cast<WorkerFn>(tramp);
    unsigned char jmp[7] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
    int rel = static_cast<int>(stub - (cl + RvaWorker + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(cl + RvaWorker, jmp, 7);
}
}
