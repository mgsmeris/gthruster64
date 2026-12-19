// Low-resolution-first texture loading for the game's material system (materialsystem.dll).
//
// The engine loads every texture a map names at full resolution before the first frame:
// on rp_paralake_city_v6 that is about 6,000 textures and 4 GB of file data, read, decoded
// and uploaded on the game thread (docs/scouting-notes.md).
//
// The engine also has a per-texture size limit (word at CTexture+3Eh, its "exclude"
// mechanism): the mip-skip computation (rva 3C370) halves the size until both sides fit
// the limit, and the file read that follows only covers the mips that are left. This file
// uses that stock mechanism: eligible textures get a limit when they are first loaded, and
// the limit is lifted, a few textures per frame, for those that are actually drawn.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>

namespace texstream
{
// CTexture fields (materialsystem, Dec 2026 build)
constexpr size_t OffFlags = 0x18, OffWidth = 0x28, OffHeight = 0x2A, OffDepth = 0x2C, OffFrames = 0x36, OffLimit = 0x3E;
// VTF flags that rule a texture out: no mips to drop, asked to keep full size, cubemap,
// or not a plain file texture.
constexpr unsigned FlagNoMip = 0x100, FlagNoLod = 0x200, FlagProcedural = 0x800, FlagEnvMap = 0x4000,
                   FlagRenderTarget = 0x8000, FlagDepthTarget = 0x10000;

// 128 made the switch to full size plainly visible in play; at 512 only textures of 1024
// pixels and more start reduced, and the step up is one or two mip levels.
inline unsigned short g_lowLimit = 512;
inline std::atomic<uint64_t> g_seen, g_limited;

template <class T> T& Field(void* tex, size_t off) { return *reinterpret_cast<T*>(static_cast<unsigned char*>(tex) + off); }

// Decided after the file header has been read into the texture, before the mip skip.
inline bool Eligible(void* tex)
{
    unsigned flags = Field<unsigned>(tex, OffFlags);
    if (flags & (FlagNoMip | FlagNoLod | FlagProcedural | FlagEnvMap | FlagRenderTarget | FlagDepthTarget)) return false;
    if (Field<unsigned short>(tex, OffDepth) > 1 || Field<unsigned short>(tex, OffFrames) != 1) return false;
    if (Field<unsigned short>(tex, OffLimit) != 0) return false;   // the engine's own limit is in use
    unsigned short w = Field<unsigned short>(tex, OffWidth), h = Field<unsigned short>(tex, OffHeight);
    return w > g_lowLimit || h > g_lowLimit;
}

// ---- which textures are small, and which of those are being drawn -------------------------
// A fixed open-addressing table keyed by texture pointer. An entry in state Small or Wanted
// holds one engine reference on its texture, so that pointer is valid; a Gone entry holds
// none and its pointer must not be followed. The game thread owns the table. The render
// thread (CTexture::Bind) only flips Small to Wanted, or hands a small texture it has no
// live entry for to the game thread through a short list.
enum State : uint32_t { Empty, Small, Wanted, Gone };
struct Entry { std::atomic<void*> tex; std::atomic<uint32_t> state; };
constexpr size_t TableSize = 1 << 15;
constexpr int OffRefs = 0x20;
inline Entry g_table[TableSize];
inline std::atomic<int> g_count, g_wanted;
inline std::atomic<void*> g_found[64];              // small textures seen in Bind without a live entry; each holds a reference
inline void* g_promoting;                           // game thread only
inline std::atomic<uint64_t> g_promoted, g_unused;
inline uint64_t g_promoteTicks;

inline size_t Slot(void* tex) { return (reinterpret_cast<uintptr_t>(tex) * 0x9E3779B97F4A7C15ull) >> 49; }   // top 15 bits

inline Entry* Find(void* tex)
{
    for (size_t i = Slot(tex), n = 0; n < TableSize; i = (i + 1) & (TableSize - 1), n++)
    {
        void* t = g_table[i].tex.load(std::memory_order_acquire);
        if (t == tex) return &g_table[i];
        if (!t) return nullptr;
    }
    return nullptr;
}

// CTexture virtuals used here (vtable slots): 10 add a reference, 11 drop it,
// 13 Download(rect, flags), 30 Bind(sampler, frame, extra).
template <class F> F Virtual(void* tex, int slot) { return reinterpret_cast<F>((*static_cast<void***>(tex))[slot]); }
inline void AddRef(void* tex) { Virtual<void (*)(void*)>(tex, 10)(tex); }
inline void Release(void* tex) { Virtual<void (*)(void*)>(tex, 11)(tex); }

// Game thread. Makes sure the texture has a live entry in the given state. haveRef: the
// caller already took the reference the entry will hold. False when the table is full.
inline bool Track(void* tex, State state, bool haveRef)
{
    for (size_t i = Slot(tex), n = 0; n < TableSize; i = (i + 1) & (TableSize - 1), n++)
    {
        Entry& e = g_table[i];
        void* t = e.tex.load(std::memory_order_relaxed);
        if (t && t != tex) continue;
        if (!t && g_count.load(std::memory_order_relaxed) >= static_cast<int>(TableSize / 2)) break;
        uint32_t was = t ? e.state.load(std::memory_order_acquire) : static_cast<uint32_t>(Empty);
        bool live = was == Small || was == Wanted;
        if (live && haveRef) Release(tex);              // the entry already holds one
        if (!live && !haveRef) AddRef(tex);
        if (state == Wanted && was != Wanted) g_wanted.fetch_add(1, std::memory_order_relaxed);
        if (!(live && state == Small)) e.state.store(state, std::memory_order_release);   // never demote Wanted
        if (!t) { e.tex.store(tex, std::memory_order_release); g_count.fetch_add(1, std::memory_order_relaxed); }
        return true;
    }
    if (haveRef) Release(tex);
    return false;
}

// Any thread: the texture is being bound for drawing.
using BindFn = void (*)(void* tex, int sampler, int frame, int extra);
inline BindFn g_origBind;

inline void HookBind(void* tex, int sampler, int frame, int extra)
{
    if (Field<unsigned short>(tex, OffLimit) == g_lowLimit && g_lowLimit)
    {
        Entry* e = Find(tex);
        uint32_t st = e ? e->state.load(std::memory_order_acquire) : static_cast<uint32_t>(Empty);
        if (st == Small)
        {
            if (e->state.compare_exchange_strong(st, Wanted, std::memory_order_acq_rel)) g_wanted.fetch_add(1, std::memory_order_relaxed);
        }
        else if (st != Wanted)
        {
            // Small, but not tracked (released as unused earlier, then used again): hand it over.
            bool listed = false;
            for (auto& f : g_found) if (f.load(std::memory_order_relaxed) == tex) { listed = true; break; }
            if (!listed)
            {
                AddRef(tex);
                void* none = nullptr;
                bool stored = false;
                for (auto& f : g_found) { none = nullptr; if (f.compare_exchange_strong(none, tex, std::memory_order_acq_rel)) { stored = true; break; } }
                if (!stored) Release(tex);
            }
        }
    }
    g_origBind(tex, sampler, frame, extra);
}

// Game thread, once per frame: bring wanted textures to full size until the time budget is
// spent. Each one is a stock reload with the limit lifted. Returns how many were done.
inline int Promote(uint64_t budgetTicks, uint64_t (*now)())
{
    for (auto& f : g_found)
        if (void* tex = f.exchange(nullptr, std::memory_order_acq_rel)) Track(tex, Wanted, true);
    if (g_wanted.load(std::memory_order_relaxed) <= 0) return 0;
    static size_t cursor;
    uint64_t start = now();
    int done = 0;
    for (size_t n = 0; n < TableSize && g_wanted.load(std::memory_order_relaxed) > 0; n++)
    {
        Entry& e = g_table[cursor];
        cursor = (cursor + 1) & (TableSize - 1);
        if (e.state.load(std::memory_order_acquire) != Wanted) continue;
        void* tex = e.tex.load(std::memory_order_relaxed);
        g_wanted.fetch_sub(1, std::memory_order_relaxed);
        e.state.store(Gone, std::memory_order_release);
        if (Field<unsigned short>(tex, OffLimit) == g_lowLimit)
        {
            Field<unsigned short>(tex, OffLimit) = 0;
            g_promoting = tex;
            Virtual<void (*)(void*, void*, int)>(tex, 13)(tex, nullptr, 0);
            g_promoting = nullptr;
            g_promoted.fetch_add(1, std::memory_order_relaxed);
            done++;
        }
        Release(tex);
        if (now() - start >= budgetTicks) break;
    }
    g_promoteTicks += now() - start;
    return done;
}

// Game thread, now and then: a small texture whose only reference is ours is used by
// nothing any more (its map ended). Give the reference back so the engine can unload it,
// and drop dead entries when the table is filling up.
inline void Sweep()
{
    int live = 0;
    for (Entry& e : g_table)
    {
        void* tex = e.tex.load(std::memory_order_relaxed);
        if (!tex) continue;
        uint32_t st = e.state.load(std::memory_order_acquire);
        if (st == Small && Field<int>(tex, OffRefs) <= 1 && e.state.compare_exchange_strong(st, Gone, std::memory_order_acq_rel))
        {
            Release(tex);
            g_unused.fetch_add(1, std::memory_order_relaxed);
        }
        else if (st == Small || st == Wanted) live++;
    }
    if (g_count.load(std::memory_order_relaxed) < static_cast<int>(TableSize / 4)) return;
    // Rebuild with the live entries only. A Bind that misses its entry meanwhile takes the
    // hand-over path, which ends in the same entry.
    static Entry keep[TableSize / 2];
    int n = 0;
    for (Entry& e : g_table)
    {
        uint32_t st = e.state.load(std::memory_order_acquire);
        if (st == Small || st == Wanted) { keep[n].tex.store(e.tex.load()); keep[n].state.store(st); n++; }
    }
    for (Entry& e : g_table) { e.state.store(Empty, std::memory_order_release); e.tex.store(nullptr, std::memory_order_release); }
    g_count.store(0); g_wanted.store(0);
    for (int i = 0; i < n; i++) Track(keep[i].tex.load(), static_cast<State>(keep[i].state.load()), true);
}

// Game thread, when the hooks are removed: give every reference back. Small textures
// stay small until something reloads them.
inline void ReleaseAll()
{
    for (auto& f : g_found)
        if (void* tex = f.exchange(nullptr, std::memory_order_acq_rel)) Release(tex);
    for (Entry& e : g_table)
    {
        void* tex = e.tex.load(std::memory_order_relaxed);
        if (!tex) continue;
        uint32_t st = e.state.exchange(Gone, std::memory_order_acq_rel);
        if (st == Small || st == Wanted) Release(tex);
    }
    g_wanted.store(0);
}

// Replaces the call to the mip-skip computation inside the file load (rva 3EFAA).
using MipSkipFn = int (*)(void* tex, bool flag, void* vtf);
inline MipSkipFn g_origMipSkip;

inline int HookMipSkip(void* tex, bool flag, void* vtf)
{
    g_seen.fetch_add(1, std::memory_order_relaxed);
    if (tex != g_promoting && Eligible(tex) && Track(tex, Small, false))
    {
        Field<unsigned short>(tex, OffLimit) = g_lowLimit;
        g_limited.fetch_add(1, std::memory_order_relaxed);
    }
    return g_origMipSkip(tex, flag, vtf);
}
}
