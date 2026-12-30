// Threaded bone setup for client.dll, with GMod's Lua guards closed on the worker.
//
// C_BaseAnimating::SetupBones (rva 1A5A60) lists an entity for the threaded pass only when
// it has no Lua bone callback (count at entity+167Ch), no bone manipulator (vtable +800h
// returns null), 16 bones or more (1A5D1E) and no move parent (docs/engine-study.md finding 6).
// The worker item (rva 1A6340) re-checks only the move parent, so a callback or manipulator added between
// listing and the pass would run Lua on a worker. The hook below re-checks both on the
// worker and leaves such an entity to the game thread, which sets up its bones on demand.
// The same goes for an entity whose model data is not attached yet (a worker would load the
// file) or whose bone array has another size than its model: SetupBones writes one matrix per
// bone of the model. The game thread takes a share of the pass and leaves it when all of it is
// done, so nothing the hook checked changes before it is used (docs/bone-setup-design.md).
//
// Positions. SetupBones asks for the entity's render origin and angles (1A5E46, 1A5E52), and that resolves
// its position: C_BaseEntity::CalcAbsolutePosition (1B11F0) returns at once unless flag 800h at entity+1F8h
// says the position is unresolved; otherwise it clears the flag, computes the position, from the move parent's
// where there is one (1B4D50, which resolves that one first), and calls the entity's virtual +5D0h. The slot
// holds 174B30 in every entity class, and its only other caller (1B1730, the same code for bone-merged
// entities) runs on the game thread after the pass. 174B30 calls ENT:CalcAbsolutePosition, which may put the
// entity somewhere else, when the Lua object at entity+920h holds a function (its slot +130h, B0FD0: the type
// AFBB0 returns from object+0Ch is 6) and the entity has a Lua table. On any thread but the game's it returns
// without the call. A position resolved on a worker therefore leaves Lua out: the function is not called for
// that change, and the entity stands where the function would not have left it. Without the pass, which is the
// game's default, the game thread resolves the position at the first request. So no worker resolves a position
// that Lua has a function for:
//   - The worker hook leaves an entity to the game thread while its position is unresolved and the Lua object
//     holds a function. An entity of the pass has no move parent, so its position depends on no other.
//   - A setup also asks for positions of other entities: what its IK targets rest on and what its IK ground
//     traces meet (sdk2013 c_baseanimating.cpp, UpdateIKLocks and CalculateIKLocks; the switch that keeps the
//     traces from resolving anything, 1B8C20, does nothing off the game thread). A patch in
//     CalcAbsolutePosition, behind its test of the flag (1B121C), returns with the position still unresolved
//     while the pass runs (the byte at 93D845h, which only ThreadedBoneSetup sets and clears) when the request
//     comes from another thread than the game's and Lua has a function for the entity or for one of the
//     unresolved move parents the position would be computed from, or one of them takes its place from its
//     parent's bones (see nested setups). The worker reads the position of the last
//     resolution, as every caller does wherever the engine itself has recomputation switched off (87D085h, the
//     function's first test), and the game thread resolves it at the next request, with the Lua call. What the
//     game thread asks for is resolved as without the patch, in its share of the pass too: it calls Lua there
//     as the game does.
// The type is read from the Lua object and not asked through its virtual, which warns and resets an object
// left from an earlier Lua state. A stale 6 there only keeps a position for the game thread.
//
// Nested setups. The worker hook sees the entity of an item only, and a setup sets up other entities on its way:
// CalculateIKLocks asks every animating entity within 64 units of an attachment target for an attachment
// (19929D to 199340), and a position taken from the move parent's bones sets those up first, for a followed
// bone or an attachment in 1B4D50, for a bone merge in 183F60 (through slot +2C8h, 19DDB0). SetupBones calls
// the Lua bone callbacks on whatever thread it runs (BuildTransformations, 198ED7, which nothing but SetupBones
// calls: 1A61C8). A patch at its entry (1A5A60) therefore refuses a worker the setup of an entity with a
// callback or a manipulator while the pass runs: SetupBones returns false, as it does when another thread holds
// the entity's lock (1A5BB7), and the game thread sets the entity up at its next request. GetAttachment answers
// a refused setup with the entity's origin and angles (19E04C). The position functions do not ask whether the
// setup was done: they go on with the bones of the last setup (1B4E19, 183FD7) or with the parent's origin
// (1B4F37), and the position counts as resolved. So the patch in CalcAbsolutePosition keeps every position a
// worker asks for that is taken from a move parent's bones, and the game thread resolves it.
// The game thread runs Lua in its share of the pass, and Lua can give an entity a bone callback after a worker
// has passed the entry with it. So a second patch, at the loop of the callbacks itself (198ED7), has every other
// thread than the game's leave the loop out while the pass runs. The count of what it left out stays 0 unless
// that happened.
//
// Counts. The worker hook counts the entities of the pass: set up on a worker, or left to the game thread and
// why. What the game does not list never reaches the pass, so the setups computed outside it are counted where
// each of them comes by: SetupBones calls an empty function with the entity (1A5EDE) before it marks the entity
// as being set up. Only models flagged as static props, which copy one matrix, do not get there. The call goes
// through CountSetup, which sorts the setup by the first of the game's own reasons not to list the entity
// (1A5CF1 to 1A5D54).
//
// ThreadedBoneSetup (rva 1A7560) copies cl_threaded_bone_setup into its flag every frame
// ("test eax,eax; ...; setne [93D846h]"); the threaded_bones option rewrites that test to
// "or al,1" so the pass always runs. The worker hook, the position patch and the patches at the entry of
// SetupBones and at the loop of the callbacks go in before that and come out after it.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include "engine/detour.h"

namespace bones
{
using enginepatch::FunctionSite;

constexpr size_t RvaWorker = 0x1A6340, RvaWorkerResume = 0x1A6347, RvaFlagTest = 0x1A758F;
constexpr size_t OffCallbacks = 0x167C, SlotManipulator = 0x800;
constexpr size_t OffBoneCount = 0x1A88, OffStudio = 0x1AF0, HdrBones = 0x9C;   // m_CachedBoneData.Count(), CStudioHdr*, studiohdr_t::numbones
constexpr int ListedBones = 16;                                                // an entity with fewer is not listed
constexpr size_t RvaBoneCountRead = 0x1A5D1E, RvaStudioRead = 0x1A5DCD, RvaHdrBonesRead = 0x1A5E01;
constexpr size_t RvaSetupCall = 0x1A5EDE, RvaSetupCallee = 0x574F0;            // in SetupBones: an empty function, called with the entity
inline const unsigned char BoneCountCode[] = { 0x41, 0x83, 0xBE, 0x80, 0x1A, 0x00, 0x00, 0x10 };   // cmp [r14+1A80h],10h (r14 = entity+8)
inline const unsigned char StudioCode[] = { 0x4D, 0x8B, 0xA7, 0xF0, 0x1A, 0x00, 0x00 };            // mov r12,[r15+1AF0h]
inline const unsigned char HdrBonesCode[] = { 0x49, 0x8B, 0x04, 0x24, 0x39, 0xA8, 0x9C, 0x00, 0x00, 0x00 };   // mov rax,[r12]; cmp [rax+9Ch],ebp
inline const unsigned char WorkerCode[] = { 0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0x01, 0x41, 0x8B, 0x88, 0x0C, 0x02, 0x00, 0x00 };
inline const unsigned char FlagCode[] = { 0x8B, 0x40, 0x58, 0x85, 0xC0, 0x48, 0x89, 0x7C, 0x24, 0x60, 0x0F, 0x95, 0x05 };   // from 1A758C
inline const unsigned char FlagNew[2] = { 0x0C, 0x01 };                                                                  // or al,1

// What the position guard reads, and the functions it was read from.
constexpr FunctionSite ResolvePosition = { 0x1B11F0, 0x331, 0x0e9c92a956d06786ull };       // C_BaseEntity::CalcAbsolutePosition
constexpr FunctionSite CallLuaPosition = { 0x174B30, 0x16E, 0x22f1d84e0ca76082ull };       // entity vtable +5D0h
constexpr FunctionSite LuaObjectIsFunction = { 0xB0FD0, 0x15, 0xa413cd867acdbc05ull };     // Lua object vtable +130h
constexpr FunctionSite LuaObjectType = { 0xAFBB0, 0x4F, 0x974d2133cb4b232bull };           // Lua object vtable +18h
constexpr size_t RvaPositionPatch = 0x1B121C, RvaPositionResume = 0x1B1227, RvaPositionReturn = 0x1B1517;
constexpr size_t RvaInPass = 0x93D845, RvaInPassSet = 0x1A75BB, RvaEntityList = 0x881F78;
inline const unsigned char PositionCode[] = { 0x48, 0x89, 0x58, 0x08, 0x48, 0x8D, 0x99, 0x58, 0x07, 0x00, 0x00 };   // mov [rax+8],rbx; lea rbx,[rcx+758h]
inline const unsigned char InPassCode[] = { 0xC6, 0x05, 0x83, 0x62, 0x79, 0x00, 0x01 };                             // mov byte [93D845h],1
constexpr size_t OffFlags = 0x1F8, OffMoveParent = 0x20C, OffLuaPosition = 0x920, LuaObjectTypeAt = 0x0C;
constexpr uint32_t UnresolvedPosition = 0x800, NoEntity = 0xFFFFFFFF;
constexpr int LuaFunction = 6;
// A handle is an index into the entity list and the serial number of the entry (1B128C to 1B12C2).
constexpr uint32_t HandleIndexBits = 14, HandleIndexMask = 0x3FFF;
constexpr size_t ListEntrySize = 32, ListEntryEntity = 0x08, ListEntrySerial = 0x10;
constexpr int MaxParents = 64;                // no hierarchy is that deep; the walk ends even if parents form a ring
constexpr size_t PositionStubSize = 0x48;

// The entry of SetupBones, which is called with the entity's renderable part (entity+8), and what tells that a
// position is taken from the move parent's bones: the effects (bone merge, 1B12C8; followed bone, 1B4DB8) and the
// attachment (1B4E47).
constexpr FunctionSite SetupBones = { 0x1A5A60, 0x8D3, 0xea0ef4ae2ca17442ull };            // C_BaseAnimating::SetupBones
constexpr FunctionSite ParentTransform = { 0x1B4D50, 0x216, 0x147aa0163187002bull };       // C_BaseEntity::GetParentToWorldTransform
constexpr size_t RvaSetupEntry = 0x1A5A60, RvaSetupResume = 0x1A5A65, OffRenderable = 8;
inline const unsigned char SetupEntryCode[] = { 0x44, 0x89, 0x44, 0x24, 0x18 };            // mov [rsp+18h],r8d
constexpr size_t OffEffects = 0xC4, OffParentAttachment = 0x1FE;
constexpr uint32_t BoneMerge = 0x1, FollowBone = 0x400;
constexpr size_t SetupStubSize = 0x48;

// The loop of the Lua bone callbacks in BuildTransformations, where r14 holds the entity: the test of their count,
// the jump behind it that leaves the loop out when there are none, and where that jump goes.
constexpr FunctionSite BuildTransformations = { 0x198960, 0x64B, 0xeaa1b4f984577190ull };  // C_BaseAnimating::BuildTransformations
constexpr size_t RvaCallbackLoop = 0x198ED7, RvaCallbackResume = 0x198EDF, RvaCallbackAfter = 0x198F55;
inline const unsigned char CallbackLoopCode[] = { 0x41, 0x83, 0xBE, 0x7C, 0x16, 0x00, 0x00, 0x00 };   // cmp dword [r14+167Ch],0
constexpr size_t CallbackStubSize = 0x50;

using WorkerFn = void (*)(void** item);
using SetupCalleeFn = void(char* ent);
inline WorkerFn g_origWorker;                 // trampoline: the 7 moved bytes, then back to 1A6347
inline unsigned char* g_client;               // set with the position patch and the count of setups
inline DWORD g_gameThread;                    // the game thread: the one that put the position patch in
inline unsigned char g_positionJump[sizeof PositionCode];   // what the position patch wrote, to take it out again
inline unsigned char g_setupJump[sizeof SetupEntryCode];    // the same for the patch at the entry of SetupBones
inline unsigned char g_callbackJump[sizeof CallbackLoopCode];   // and for the patch at the loop of the callbacks
inline SetupCalleeFn* g_setupCallee;
inline enginepatch::CallPatch g_setupCount;

// Since the last report. Entities of the pass: set up on a worker, and left to the game thread, in all and by the
// first reason found.
inline std::atomic<uint64_t> g_threaded, g_leftToGame;
inline std::atomic<uint64_t> g_leftModel, g_leftLuaBones, g_leftLuaPosition;
// Setups computed outside the pass, by the first of the game's reasons not to list the entity. The others are
// entities the pass takes: not set up in the frame before, set up again in this one, or left by the hook.
inline std::atomic<uint64_t> g_outsideLuaBones, g_outsideSmall, g_outsideParent, g_outsideOther;
inline std::atomic<uint64_t> g_positionsKept;   // positions the patch kept for the game thread
inline std::atomic<uint64_t> g_nestedRefused;   // setups asked for on the way of another that a worker was refused
inline std::atomic<uint64_t> g_callbacksSkipped;   // setups on a worker that found Lua bone callbacks and left them out

// The model is attached and its bone array has the model's size.
inline bool ModelReady(const char* ent)
{
    auto studio = *reinterpret_cast<const char* const* const*>(ent + OffStudio);
    return studio && *studio && *reinterpret_cast<const int*>(*studio + HdrBones) == *reinterpret_cast<const int*>(ent + OffBoneCount);
}

inline bool PositionUnresolved(const char* ent) { return (*reinterpret_cast<const uint32_t*>(ent + OffFlags) & UnresolvedPosition) != 0; }
inline bool HasLuaPosition(const char* ent) { return *reinterpret_cast<const int*>(ent + OffLuaPosition + LuaObjectTypeAt) == LuaFunction; }

// Lua BuildBonePositions callbacks, or a bone manipulator.
inline bool HasLuaBones(char* ent)
{
    if (*reinterpret_cast<int*>(ent + OffCallbacks) != 0) return true;
    auto manip = reinterpret_cast<void* (*)(void*, int)>((*reinterpret_cast<void***>(ent))[SlotManipulator / 8]);
    return manip(ent, 0) != nullptr;
}

// Why the game thread has to set up this entity, as the counter of that reason; nullptr when a worker may.
inline std::atomic<uint64_t>* LeftBecause(char* ent)
{
    if (!ModelReady(ent)) return &g_leftModel;
    if (HasLuaBones(ent)) return &g_leftLuaBones;
    if (PositionUnresolved(ent) && HasLuaPosition(ent)) return &g_leftLuaPosition;
    return nullptr;
}

inline void HookWorker(void** item)
{
    char* ent = static_cast<char*>(*item);
    if (std::atomic<uint64_t>* reason = LeftBecause(ent))
    {
        ++*reason;
        g_leftToGame++;
        return;
    }
    g_threaded++;
    g_origWorker(item);
}

// The entity's move parent as CalcAbsolutePosition and SetupBones find it, or nullptr.
inline const char* MoveParent(const char* ent)
{
    const uint32_t handle = *reinterpret_cast<const uint32_t*>(ent + OffMoveParent);
    if (handle == NoEntity) return nullptr;
    const char* const entry = *reinterpret_cast<const char* const*>(g_client + RvaEntityList) + (handle & HandleIndexMask) * ListEntrySize;
    if (*reinterpret_cast<const uint32_t*>(entry + ListEntrySerial) != handle >> HandleIndexBits) return nullptr;
    return *reinterpret_cast<const char* const*>(entry + ListEntryEntity);
}

// Whether the entity's position is taken from the bones of its move parent.
inline bool FollowsBones(const char* ent)
{
    return (*reinterpret_cast<const uint32_t*>(ent + OffEffects) & (BoneMerge | FollowBone)) != 0 || ent[OffParentAttachment] != 0;
}

// Whether a worker has to leave this position to the game thread. Resolving it would resolve one that Lua has a
// function for or that is taken from a parent's bones: the entity's own, or that of a move parent as far up as the
// parents are unresolved themselves (a resolved one is not computed again).
inline bool PositionLeftToGame(const char* ent)
{
    for (int parents = 0; ent && PositionUnresolved(ent); parents++)
    {
        const char* const parent = MoveParent(ent);
        if (HasLuaPosition(ent) || (parent && FollowsBones(ent)) || parents == MaxParents) return true;
        ent = parent;
    }
    return false;
}

// Asked by the stub in CalcAbsolutePosition for an entity whose position is unresolved. Only a worker's request waits.
inline bool PositionWaits(const char* ent)
{
    if (!g_client[RvaInPass] || GetCurrentThreadId() == g_gameThread || !PositionLeftToGame(ent)) return false;
    g_positionsKept++;
    return true;
}

// Asked by the stub at the entry of SetupBones while the pass runs. A worker gets no setup of an entity with Lua
// bones: the worker hook lets none through as an item, and this refuses the ones another setup asks for.
inline bool SetupRefused(char* renderable)
{
    if (GetCurrentThreadId() == g_gameThread || !HasLuaBones(renderable - OffRenderable)) return false;
    g_nestedRefused++;
    return true;
}

// Asked by the stub at the loop of the Lua bone callbacks while the pass runs. Only the game thread enters the loop.
inline bool CallbacksSkipped(const char* ent)
{
    if (GetCurrentThreadId() == g_gameThread) return false;
    if (*reinterpret_cast<const int*>(ent + OffCallbacks) != 0) g_callbacksSkipped++;
    return true;
}

// In place of the call at 1A5EDE.
inline void CountSetup(char* ent)
{
    if (!g_client[RvaInPass])
    {
        std::atomic<uint64_t>& reason = HasLuaBones(ent) ? g_outsideLuaBones
                                        : *reinterpret_cast<const int*>(ent + OffBoneCount) < ListedBones ? g_outsideSmall
                                        : MoveParent(ent) ? g_outsideParent
                                        : g_outsideOther;
        reason++;
    }
    g_setupCallee(ent);
}

// nullptr when every site is the known build, else why not.
inline const char* CheckSites(const unsigned char* cl)
{
    if (memcmp(cl + RvaWorker, WorkerCode, sizeof WorkerCode)) return "bone worker differs from the known build (or is already hooked)";
    if (memcmp(cl + RvaFlagTest - 3, FlagCode, sizeof FlagCode)) return "threaded bone switch differs from the known build (or is already rewritten)";
    if (!enginepatch::MatchesBuild(cl, SetupBones) || memcmp(cl + RvaSetupEntry, SetupEntryCode, sizeof SetupEntryCode) ||
        memcmp(cl + RvaBoneCountRead, BoneCountCode, sizeof BoneCountCode) || memcmp(cl + RvaStudioRead, StudioCode, sizeof StudioCode) || memcmp(cl + RvaHdrBonesRead, HdrBonesCode, sizeof HdrBonesCode) ||
        !enginepatch::CallsFunction(cl, RvaSetupCall, RvaSetupCallee))
        return "SetupBones differs from the known build (or is already patched)";
    if (!enginepatch::MatchesBuild(cl, BuildTransformations) || memcmp(cl + RvaCallbackLoop, CallbackLoopCode, sizeof CallbackLoopCode))
        return "BuildTransformations differs from the known build (or is already patched)";
    for (const FunctionSite& site : { ResolvePosition, CallLuaPosition, LuaObjectIsFunction, LuaObjectType, ParentTransform })
        if (!enginepatch::MatchesBuild(cl, site)) return "the position functions differ from the known build (or are already patched)";
    if (memcmp(cl + RvaInPassSet, InPassCode, sizeof InPassCode)) return "ThreadedBoneSetup differs from the known build";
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

// The stub the patched site jumps to. There rcx and r14 hold the entity, rax the address the function saves its
// registers at, the stack is aligned as before a call, and nothing else a call may change is in use: the function
// calls ThreadGetCurrentId next. An entity that waits leaves through the function's own early return.
inline void WritePositionStub(unsigned char* stub, const unsigned char* cl)
{
    static const unsigned char ask[] = { 0x50,                                  // push rax
                                         0x48, 0x83, 0xEC, 0x28,                // sub rsp,28h
                                         0xFF, 0x15, 0x25, 0x00, 0x00, 0x00,    // call [waits]
                                         0x48, 0x83, 0xC4, 0x28,                // add rsp,28h
                                         0x84, 0xC0,                            // test al,al
                                         0x58,                                  // pop rax
                                         0x75, 0x14,                            // jne leave
                                         0x49, 0x8B, 0xCE };                    // mov rcx,r14
    static const unsigned char go[] = { 0xFF, 0x25, 0x10, 0x00, 0x00, 0x00,     // jmp [resume], behind the replaced instructions
                                        0xFF, 0x25, 0x12, 0x00, 0x00, 0x00,     // leave: jmp [return]
                                        0xCC, 0xCC };
    const void* const targets[] = { reinterpret_cast<const void*>(&PositionWaits), cl + RvaPositionResume, cl + RvaPositionReturn };   // waits, resume, return
    static_assert(sizeof ask + sizeof PositionCode + sizeof go + sizeof targets == PositionStubSize);
    memcpy(stub, ask, sizeof ask);
    memcpy(stub + sizeof ask, PositionCode, sizeof PositionCode);
    memcpy(stub + sizeof ask + sizeof PositionCode, go, sizeof go);
    memcpy(stub + sizeof ask + sizeof PositionCode + sizeof go, targets, sizeof targets);
}

// The stub the entry of SetupBones jumps to. There rcx, rdx, r8 and r9 hold arguments, the fifth is on the stack,
// the stack is 8 off a 16-byte boundary as behind every call, and no other register holds anything: the function
// sets eax next. Outside the pass the stub runs the replaced instruction and goes on. A refused setup returns
// false to the function's caller.
inline void WriteSetupStub(unsigned char* stub, const unsigned char* cl)
{
    static const unsigned char ask[] = { 0x80, 0x3D, 0x00, 0x00, 0x00, 0x00, 0x00,    // cmp byte [in pass],0
                                         0x74, 0x1E,                                  // je go
                                         0x51, 0x52, 0x41, 0x50, 0x41, 0x51,          // push rcx; push rdx; push r8; push r9
                                         0x48, 0x83, 0xEC, 0x28,                      // sub rsp,28h
                                         0xFF, 0x15, 0x1F, 0x00, 0x00, 0x00,          // call [refused]
                                         0x48, 0x83, 0xC4, 0x28,                      // add rsp,28h
                                         0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,          // pop r9; pop r8; pop rdx; pop rcx
                                         0x84, 0xC0,                                  // test al,al
                                         0x75, 0x0B };                                // jne refuse
    static const unsigned char go[] = { 0xFF, 0x25, 0x0E, 0x00, 0x00, 0x00,           // go: jmp [resume], behind the replaced instruction
                                        0x33, 0xC0,                                   // refuse: xor eax,eax
                                        0xC3,                                         // ret
                                        0xCC, 0xCC, 0xCC };
    constexpr size_t InPassOperand = 2, InPassEnd = 7;   // the address is counted from the end of the instruction
    const void* const targets[] = { reinterpret_cast<const void*>(&SetupRefused), cl + RvaSetupResume };   // refused, resume
    static_assert(sizeof ask + sizeof SetupEntryCode + sizeof go + sizeof targets == SetupStubSize);
    const int32_t inPass = static_cast<int32_t>(cl + RvaInPass - (stub + InPassEnd));
    memcpy(stub, ask, sizeof ask);
    memcpy(stub + InPassOperand, &inPass, sizeof inPass);
    memcpy(stub + sizeof ask, SetupEntryCode, sizeof SetupEntryCode);
    memcpy(stub + sizeof ask + sizeof SetupEntryCode, go, sizeof go);
    memcpy(stub + sizeof ask + sizeof SetupEntryCode + sizeof go, targets, sizeof targets);
}

// The stub the test of the callback count jumps to. No volatile register holds anything there: the loop calls
// functions, and the code behind the loop is reached from it as well as from the test. The stack is on a 16-byte
// boundary. Outside the pass and on the game thread the stub runs the replaced test and goes on to the jump that
// reads its flags; any other thread goes on behind the loop.
inline void WriteCallbackStub(unsigned char* stub, const unsigned char* cl)
{
    static const unsigned char ask[] = { 0x80, 0x3D, 0x00, 0x00, 0x00, 0x00, 0x00,    // cmp byte [in pass],0
                                         0x74, 0x15,                                  // je test
                                         0x49, 0x8B, 0xCE,                            // mov rcx,r14
                                         0x48, 0x83, 0xEC, 0x20,                      // sub rsp,20h
                                         0xFF, 0x15, 0x22, 0x00, 0x00, 0x00,          // call [skipped]
                                         0x48, 0x83, 0xC4, 0x20,                      // add rsp,20h
                                         0x84, 0xC0,                                  // test al,al
                                         0x75, 0x0E };                                // jne skip
    static const unsigned char go[] = { 0xFF, 0x25, 0x14, 0x00, 0x00, 0x00,           // test: the replaced test, then jmp [resume]
                                        0xFF, 0x25, 0x16, 0x00, 0x00, 0x00,           // skip: jmp [after]
                                        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC };
    constexpr size_t InPassOperand = 2, InPassEnd = 7;   // the address is counted from the end of the instruction
    const void* const targets[] = { reinterpret_cast<const void*>(&CallbacksSkipped), cl + RvaCallbackResume, cl + RvaCallbackAfter };   // skipped, resume, after
    static_assert(sizeof ask + sizeof CallbackLoopCode + sizeof go + sizeof targets == CallbackStubSize);
    const int32_t inPass = static_cast<int32_t>(cl + RvaInPass - (stub + InPassEnd));
    memcpy(stub, ask, sizeof ask);
    memcpy(stub + InPassOperand, &inPass, sizeof inPass);
    memcpy(stub + sizeof ask, CallbackLoopCode, sizeof CallbackLoopCode);
    memcpy(stub + sizeof ask + sizeof CallbackLoopCode, go, sizeof go);
    memcpy(stub + sizeof ask + sizeof CallbackLoopCode + sizeof go, targets, sizeof targets);
}

// Memory within 2 GB of cl for the position stub and, behind it, the stubs of SetupBones' entry and of the callback
// loop and the jump of the setup count. Kept for the life of the process.
inline unsigned char* Stubs(const unsigned char* cl)
{
    static unsigned char* const stubs = enginepatch::AllocateNear(cl, PositionStubSize + SetupStubSize + CallbackStubSize + enginepatch::AbsoluteJumpSize);
    return stubs;
}

// Game thread, between frames, after CheckSites. The calling thread is taken for the game thread from here on.
inline bool HookPositionSite(unsigned char* cl)
{
    unsigned char* const stub = Stubs(cl);
    if (!stub) return false;
    g_client = cl;
    g_gameThread = GetCurrentThreadId();
    WritePositionStub(stub, cl);
    FlushInstructionCache(GetCurrentProcess(), stub, PositionStubSize);
    memset(g_positionJump, 0x90, sizeof g_positionJump);
    memcpy(g_positionJump, enginepatch::Rel32(0xE9, cl + RvaPositionPatch, stub).bytes, sizeof(enginepatch::Rel32Instruction));
    return Write(cl + RvaPositionPatch, g_positionJump, sizeof g_positionJump);
}

// Game thread, between frames. nullptr when the site has its own bytes again, else why not.
inline const char* UnhookPositionSite()
{
    const enginepatch::Restore result = enginepatch::RestoreCode(g_client + RvaPositionPatch, g_positionJump, PositionCode, sizeof PositionCode);
    return enginepatch::RestoreWhy(result, "another module has changed CalcAbsolutePosition since");
}

// Game thread, between frames, after HookPositionSite, which notes the client and the game thread.
inline bool HookSetupEntry(unsigned char* cl)
{
    unsigned char* const stub = Stubs(cl) + PositionStubSize;
    WriteSetupStub(stub, cl);
    FlushInstructionCache(GetCurrentProcess(), stub, SetupStubSize);
    memcpy(g_setupJump, enginepatch::Rel32(0xE9, cl + RvaSetupEntry, stub).bytes, sizeof g_setupJump);
    return Write(cl + RvaSetupEntry, g_setupJump, sizeof g_setupJump);
}

// Game thread, between frames. nullptr when the entry has its own bytes again, else why not.
inline const char* UnhookSetupEntry()
{
    const enginepatch::Restore result = enginepatch::RestoreCode(g_client + RvaSetupEntry, g_setupJump, SetupEntryCode, sizeof SetupEntryCode);
    return enginepatch::RestoreWhy(result, "another module has changed the entry of SetupBones since");
}

// Game thread, between frames, after HookPositionSite.
inline bool HookCallbackLoop(unsigned char* cl)
{
    unsigned char* const stub = Stubs(cl) + PositionStubSize + SetupStubSize;
    WriteCallbackStub(stub, cl);
    FlushInstructionCache(GetCurrentProcess(), stub, CallbackStubSize);
    memset(g_callbackJump, 0x90, sizeof g_callbackJump);
    memcpy(g_callbackJump, enginepatch::Rel32(0xE9, cl + RvaCallbackLoop, stub).bytes, sizeof(enginepatch::Rel32Instruction));
    return Write(cl + RvaCallbackLoop, g_callbackJump, sizeof g_callbackJump);
}

// Game thread, between frames. nullptr when the test is the game's again, else why not.
inline const char* UnhookCallbackLoop()
{
    const enginepatch::Restore result = enginepatch::RestoreCode(g_client + RvaCallbackLoop, g_callbackJump, CallbackLoopCode, sizeof CallbackLoopCode);
    return enginepatch::RestoreWhy(result, "another module has changed BuildTransformations since");
}

// Game thread, between frames, after CheckSites.
inline bool HookSetupCount(unsigned char* cl)
{
    unsigned char* const stubs = Stubs(cl);
    if (!stubs) return false;
    g_client = cl;
    g_setupCallee = reinterpret_cast<SetupCalleeFn*>(cl + RvaSetupCallee);
    return g_setupCount.Write(cl + RvaSetupCall, stubs + PositionStubSize + SetupStubSize + CallbackStubSize, reinterpret_cast<const void*>(&CountSetup));
}

// Game thread, between frames. nullptr when the call is the game's again, else why not.
inline const char* UnhookSetupCount() { return g_setupCount.Remove(); }
}
