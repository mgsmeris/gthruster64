// Staged vertex fill for model meshes (studiorender.dll).
//
// When a model is first drawn, the engine builds its meshes on the game thread: for each
// strip group (studiorender 63990) it locks a static vertex buffer (mesh vtable slot
// 90h), writes every vertex through the pointers the lock returned, then unlocks it (slot
// A8h) with the same descriptor. The lock returns write-combined graphics memory, and the
// per-vertex code writes it in small scattered stores; on a large model that is tens of
// milliseconds per mesh and the stutter seen when a prop is spawned.
//
// Here the lock is passed through, then the descriptor's vertex pointers are moved into an
// ordinary memory buffer of the same layout. The engine fills that buffer, and at the
// unlock the whole buffer is copied into the graphics memory in one sequential pass and
// the original pointers are put back before the engine's unlock runs.
//
// The descriptor layout is checked on every lock: every component the lock reports must
// use the common vertex stride and point inside the first vertex. If anything differs,
// that mesh is filled the stock way.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <intrin.h>

namespace meshstage
{
// VertexDesc_t (Dec 2026 build): 18 component sizes, the vertex size, then 18 component
// pointers in the same order (position, bone weight, bone index, normal, color, specular,
// 8 texture coordinates, tangent S, tangent T, wrinkle, user data).
constexpr int Components = 18;
constexpr size_t OffSizes = 0x00, OffVertexSize = 0x48, OffCompression = 0x4C, OffPointers = 0x58;
constexpr int UserData = 17, CompressionOn = 1;     // component index; VERTEX_COMPRESSION_ON
constexpr size_t MaxStage = 64u << 20;              // larger meshes are filled the stock way

using LockFn = uint64_t(*)(void* mesh, int verts, int indices, void* desc, uint64_t extra);
using UnlockFn = uint64_t(*)(void* mesh, int verts, int indices, void* desc, uint64_t extra);
constexpr size_t SlotLock = 0x90 / 8, SlotUnlock = 0xA8 / 8;

inline std::atomic<uint64_t> g_staged, g_stock, g_vertices, g_fillTicks, g_copyTicks;

// Why a mesh was filled the stock way (one counter per reason, per mesh, not per vertex).
enum Reject { RejBusy, RejHeader, RejTooBig, RejSize, RejOutside, RejAlloc, RejCount };
inline const char* const RejectName[RejCount] = { "busy", "header", "too big", "component size", "component outside vertex", "no memory" };
inline std::atomic<uint64_t> g_reject[RejCount];

// The first rejected descriptor of each reason, kept for the log (written once, read by the logger).
struct RejectSample { std::atomic<bool> taken; bool ready; int verts, stride, compression, component; int sizes[18]; long long offsets[18]; };
inline RejectSample g_sample[RejCount];

struct Active
{
    void* desc = nullptr;
    unsigned char* real = nullptr;                   // first vertex in graphics memory
    size_t bytes = 0;
    void* saved[Components] = {};
    uint64_t started = 0;
};
inline thread_local Active t_active;
inline thread_local unsigned char* t_stage;
inline thread_local size_t t_stageSize;

inline int& SizeOf(void* desc, int i) { return reinterpret_cast<int*>(static_cast<char*>(desc) + OffSizes)[i]; }
inline unsigned char*& PtrOf(void* desc, int i) { return reinterpret_cast<unsigned char**>(static_cast<char*>(desc) + OffPointers)[i]; }

inline unsigned char* StageBuffer(size_t bytes)
{
    if (bytes <= t_stageSize) return t_stage;
    if (t_stage) VirtualFree(t_stage, 0, MEM_RELEASE);
    size_t size = (bytes + 0xFFFFF) & ~size_t(0xFFFFF);
    t_stage = static_cast<unsigned char*>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    t_stageSize = t_stage ? size : 0;
    return t_stage;
}

// Count a reject and keep the first descriptor of that kind for the log.
inline bool Rejected(Reject why, void* desc, int verts, int component)
{
    g_reject[why].fetch_add(1, std::memory_order_relaxed);
    RejectSample& s = g_sample[why];
    if (!s.taken.exchange(true))
    {
        auto d = static_cast<char*>(desc);
        unsigned char* base = PtrOf(desc, 0);
        s.verts = verts; s.component = component;
        s.stride = *reinterpret_cast<int*>(d + OffVertexSize);
        s.compression = *reinterpret_cast<int*>(d + OffCompression);
        for (int i = 0; i < Components; i++)
        { s.sizes[i] = SizeOf(desc, i); s.offsets[i] = static_cast<long long>(PtrOf(desc, i) - base); }
        std::atomic_thread_fence(std::memory_order_release);
        s.ready = true;
    }
    return false;
}

// After the engine's lock: move the vertex pointers into the stage buffer, or leave the
// descriptor as it is. Returns true when staged.
inline bool Redirect(void* desc, int verts)
{
    int stride = *reinterpret_cast<int*>(static_cast<char*>(desc) + OffVertexSize);
    unsigned char* base = PtrOf(desc, 0);
    if (verts <= 0 || stride < 4 || stride > 512 || !base || SizeOf(desc, 0) != stride) return Rejected(RejHeader, desc, verts, -1);
    size_t bytes = static_cast<size_t>(verts) * static_cast<size_t>(stride);
    if (bytes > MaxStage) return Rejected(RejTooBig, desc, verts, -1);
    int compression = *reinterpret_cast<int*>(static_cast<char*>(desc) + OffCompression);
    unsigned keep = 0;                                            // components whose pointer stays as the lock left it
    for (int i = 0; i < Components; i++)
    {
        int s = SizeOf(desc, i);
        if (s == 0) { keep |= 1u << i; continue; }                // absent: points at a dummy, left alone
        unsigned char* p = PtrOf(desc, i);
        if (s != stride) return Rejected(RejSize, desc, verts, i);
        // Compressed vertices pack the tangent into the normal (studiorender C6E0 ends with
        // "or [normal], tangent"); the user-data element has no bytes and points one past the
        // vertex. It is never written through, so it keeps its original pointer.
        if (i == UserData && compression == CompressionOn && p == base + stride) { keep |= 1u << i; continue; }
        if (p < base || p >= base + stride) return Rejected(RejOutside, desc, verts, i);
    }
    unsigned char* stage = StageBuffer(bytes);
    if (!stage) return Rejected(RejAlloc, desc, verts, -1);
    memset(stage, 0, bytes);
    Active& a = t_active;
    a.desc = desc; a.real = base; a.bytes = bytes;
    for (int i = 0; i < Components; i++)
    {
        a.saved[i] = PtrOf(desc, i);
        if (!(keep & (1u << i))) PtrOf(desc, i) = stage + (PtrOf(desc, i) - base);
    }
    a.started = __rdtsc();
    return true;
}

// Before the engine's unlock: copy the filled vertices across and put the pointers back.
inline void Flush(void* desc)
{
    Active& a = t_active;
    if (!a.desc || a.desc != desc) return;
    uint64_t t0 = __rdtsc();
    memcpy(a.real, t_stage, a.bytes);
    for (int i = 0; i < Components; i++) PtrOf(desc, i) = static_cast<unsigned char*>(a.saved[i]);
    uint64_t t1 = __rdtsc();
    g_fillTicks.fetch_add(t0 - a.started, std::memory_order_relaxed);
    g_copyTicks.fetch_add(t1 - t0, std::memory_order_relaxed);
    a.desc = nullptr;
}

inline uint64_t HookLock(void* mesh, int verts, int indices, void* desc, uint64_t extra)
{
    auto lock = reinterpret_cast<LockFn>((*reinterpret_cast<void***>(mesh))[SlotLock]);
    uint64_t r = lock(mesh, verts, indices, desc, extra);
    bool busy = t_active.desc != nullptr;
    if (busy) Rejected(RejBusy, desc, verts, -1);
    if (!busy && Redirect(desc, verts))
    {
        g_staged.fetch_add(1, std::memory_order_relaxed);
        g_vertices.fetch_add(static_cast<uint64_t>(verts), std::memory_order_relaxed);
    }
    else g_stock.fetch_add(1, std::memory_order_relaxed);
    return r;
}

inline uint64_t HookUnlock(void* mesh, int verts, int indices, void* desc, uint64_t extra)
{
    Flush(desc);
    auto unlock = reinterpret_cast<UnlockFn>((*reinterpret_cast<void***>(mesh))[SlotUnlock]);
    return unlock(mesh, verts, indices, desc, extra);
}
}
