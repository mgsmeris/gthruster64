// Displacement shadow vertices for engine.dll, rewritten with the mesh builder in registers.
//
// CShadowMgr::RenderShadowList (rva 150120) calls rva D8980 once per displacement shadow
// decal (AddDisplacementShadowsToMeshBuilder's per-decal step): it asks the shadow manager
// (*[4D9088], vtable +108h) for the decal's texture transform and fade, then walks the
// decal's fragments ([4D7D20] + 18h each: vertex count +0, vertices +8, next +12h) and
// writes every vertex (pos, colour, texcoord 0) and a triangle fan of indices into the
// CMeshBuilder. The shipped code re-reads and re-writes all 12 vertex pointers, the vertex
// count and the index position through memory for every vertex: in the 3D skybox this one
// step was 2.86 s of 2.97 s of shadow time in 30 s (542672 calls, about 30 per draw).
//
// Fast() does the same float operations in the same order (mulss/addss/maxss/comiss/
// cvttss2si through intrinsics; the two texture coordinates as one packed mulps/addps,
// the same rounding per lane), writes the same bytes to the same addresses, and leaves the
// builder in the same state. Only the position, colour and texcoord 0 pointers move per
// vertex; the other 8 are advanced once by vertices x stride at the end, and the vertex
// count once, which is where the per-vertex adds end up. The self-test runs both on the
// same input and compares. The entry is replaced with a jump; removal writes the bytes back.
//
// Vertex cache. After the rewrite the step still waited on memory:
// a skybox decal has about 110 fragments of 3 vertices, each fragment's vertices a separate
// allocation reached through the fragment list. The finished vertices of a decal depend only on
// its fragments and the 8 floats the shadow manager returns (texture origin and size, fade), so
// they are kept per decal in one contiguous array and copied out while both are unchanged, with the
// decal's triangle indices as they are for a first vertex of 0. The shadow material's vertex (32
// bytes: position, colour, texcoord 0, 8 bytes nobody reads) takes a cached vertex in two stores.
// Fragments change only through the engine's fragment allocation D8140
// (AllocateShadowDecalFragment(decal, vertexCount), the one caller D69B0 fills the vertices
// right after it; the frees D8670 and D83A0 leave the decal with no fragments, which the step
// skips before it looks at the cache). The allocation's entry is hooked with a stub that counts
// a generation per decal handle, so a decal whose fragments were rebuilt into the same handles
// is still seen as changed. A decal is cached on its second unchanged draw, so shadows that move
// every frame pay one compare and nothing else.
//
// Kept vertices. What was left of the time was that copy (docs/skybox-coverage.md, "Displacement shadows"). When our material system
// draws the game, the locked mesh is its own, and the render thread copies the batch once more anyway: the mesh takes a pointer
// to the decal's vertices instead (matsys/kept_vertices.h) and the render thread reads them there. The builder ends in the same state.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "engine/patch.h"
#include "matsys/kept_vertices.h"

namespace dispshadow
{
constexpr size_t RvaStep = 0xD8980;
constexpr size_t RvaShadowMgr = 0x4D9088, RvaDecals = 0x4D7CF8, RvaFragments = 0x4D7D20, Rva255 = 0x39B8FC;
inline const unsigned char StepCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x55,
                                          0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x40, 0x0F, 0xB7, 0xC2, 0x48, 0x8B, 0xF9 };

// AllocateShadowDecalFragment(this, decal handle in dx, vertex count in r8d). Its first instruction
// (mov [rsp+8], rbx, 5 bytes, no rip-relative operand) moves into the stub; the rest is the check.
constexpr size_t RvaFragmentAlloc = 0xD8140;
inline const unsigned char FragmentAllocCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
                                                   0x48, 0x89, 0x7C, 0x24, 0x20, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB7, 0xDA };
constexpr size_t FragmentAllocMoved = 5;
constexpr size_t CacheStubSize = 36;

// CMeshBuilder fields used by the step (offsets in the shipped build).
constexpr size_t MbIndexPtr = 0x118, MbIndexStride = 0x128, MbIndexMax = 0x13C, MbIndexBase = 0x140, MbIndexCur = 0x144;
constexpr size_t MbVertCount = 0x258, MbVertCur = 0x25C;
// The 12 vertex component pointers and their strides, in the order the shipped code advances them.
inline const uint16_t PtrOff[12]    = { 0x260, 0x268, 0x2B0, 0x270, 0x278, 0x280, 0x288, 0x290, 0x298, 0x2A0, 0x2A8, 0 };
inline const uint16_t StrideOff[12] = { 0x158, 0x164, 0x168, 0x170, 0x174, 0x178, 0x17C, 0x180, 0x184, 0x188, 0x18C, 0 };
constexpr int NPtr = 11;   // pos, normal, colour, texcoord 0-7

constexpr uint16_t NoHandle = 0xFFFF;
constexpr size_t DecalSize = 0x1C, DecalShadow = 0x14, DecalFirstFragment = 0x16;
constexpr size_t FragmentSize = 0x18, FragmentCount = 0, FragmentVertices = 8, FragmentNext = 0x12;
constexpr size_t ShadowVertexSize = 0x18;

inline unsigned char* g_engine;

// What the step was given since the game started: decals, their fragments, vertices, the decals
// answered from the cache, and of those the ones whose vertices were not copied. The game thread
// is the only writer, so each is a plain load and store; the shadow report (gthruster64_dll.cpp)
// reads them and takes differences.
inline std::atomic<uint64_t> g_decals{0}, g_fragments{0}, g_vertices{0}, g_cachedDecals{0}, g_keptDecals{0};

inline void Count(std::atomic<uint64_t>& total, uint64_t more)
{
    total.store(total.load(std::memory_order_relaxed) + more, std::memory_order_relaxed);
}

template <class T> inline T& At(void* p, size_t off) { return *reinterpret_cast<T*>(static_cast<char*>(p) + off); }

// One finished vertex: the bytes the step writes for position, colour and texcoord 0.
using CachedVertex = g64ms::KeptVertex;

// The decal's texture transform and fade as the shadow manager gives them, in registers.
struct ShadeParams
{
    __m128 zero, limit, texScale, texOrigin, fadeStart, fadeScale, alphaScale, alphaBias;
};

inline ShadeParams MakeShadeParams(const float* info, float limit)
{
    // Texture coordinates: s * size + origin for both axes in one packed multiply and add
    // (per lane the same rounding as the scalar mulss/addss pairs).
    return { _mm_setzero_ps(), _mm_set_ss(limit), _mm_setr_ps(info[2], info[3], 0.0f, 0.0f), _mm_setr_ps(info[0], info[1], 0.0f, 0.0f),
             _mm_set_ss(info[4]), _mm_set_ss(info[5]), _mm_set_ss(info[6]), _mm_set_ss(info[7]) };
}

inline CachedVertex ShadeVertex(const char* v, const ShadeParams& p)
{
    __m128 f = _mm_mul_ss(_mm_sub_ss(_mm_load_ss(reinterpret_cast<const float*>(v + 0x14)), p.fadeStart), p.fadeScale);
    const __m128 st = _mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(v + 0xC)));
    const __m128 uv = _mm_add_ps(_mm_mul_ps(p.texScale, st), p.texOrigin);
    f = _mm_max_ss(f, p.zero);
    f = _mm_add_ss(_mm_mul_ss(f, p.alphaScale), p.alphaBias);
    const float fv = _mm_cvtss_f32(f), lv = _mm_cvtss_f32(p.limit);
    if (!(fv < lv || fv != fv)) f = p.limit;              // comiss f,255; jc: kept when below or unordered
    CachedVertex out;
    memcpy(out.position, v, 12);
    out.colour = static_cast<unsigned char>(_mm_cvttss_si32(f)) * 0x01010101u;   // the byte in all four
    _mm_store_sd(reinterpret_cast<double*>(out.texture), _mm_castps_pd(uv));
    return out;
}

// The builder's cursors in registers while a decal is written, stored back by Finish().
class BuilderWriter
{
public:
    explicit BuilderWriter(char* mb)
        : m_mb(mb), m_pos(At<char*>(mb, PtrOff[0])), m_col(At<char*>(mb, PtrOff[2])), m_tex(At<char*>(mb, PtrOff[3])),
          m_posStride(At<int>(mb, StrideOff[0])), m_colStride(At<int>(mb, StrideOff[2])), m_texStride(At<int>(mb, StrideOff[3])),
          m_indices(At<uint16_t*>(mb, MbIndexPtr)), m_indexStride(At<unsigned char>(mb, MbIndexStride)), m_indexBase(At<uint16_t>(mb, MbIndexBase)),
          m_indexCur(At<int>(mb, MbIndexCur)), m_indexMax(At<int>(mb, MbIndexMax))
    {
    }

    void Vertex(const CachedVertex& v)
    {
        memcpy(m_pos, v.position, 12);
        memcpy(m_col, &v.colour, 4);
        memcpy(m_tex, v.texture, 8);
        m_pos += m_posStride; m_col += m_colStride; m_tex += m_texStride;
        m_written++;
    }

    // Cached vertices, in whole registers when the builder's vertex is the shadow material's.
    void Vertices(const CachedVertex* v, size_t count)
    {
        if (!TakesPackedVertices())
        {
            for (const CachedVertex* end = v + count; v != end; ++v) Vertex(*v);
            return;
        }
        g64ms::WriteKeptVertices(m_pos, v, static_cast<int>(count));
        PassPacked(count);
    }

    // Whether the mesh being built took the block for the next vertices (kept_vertices.h); they then count as written.
    bool Keep(const g64ms::KeptVerticesApi& api, g64ms::KeptVertices& block)
    {
        if (!TakesPackedVertices() || !api.take(&block, m_pos)) return false;
        PassPacked(static_cast<size_t>(block.count));
        return true;
    }

    // A decal's cached triangles, numbered from vertex 0 there and from `first` here.
    void Triangles(const uint16_t* indices, int count, int first)
    {
        if (count == 0) return;
        const uint16_t offset = static_cast<uint16_t>(first + m_indexBase);
        int i = 0;
        if (m_indexStride == 1)
        {
            const __m128i add = _mm_set1_epi16(static_cast<short>(offset));
            for (; i + 8 <= count; i += 8)
                _mm_storeu_si128(reinterpret_cast<__m128i*>(m_indices + m_indexCur + i),
                                 _mm_add_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(indices + i)), add));
        }
        for (; i < count; i++) m_indices[m_indexCur + i * m_indexStride] = static_cast<uint16_t>(indices[i] + offset);
        m_indexCur += count * m_indexStride;
        m_indexMax = m_indexCur;
        m_wroteIndex = true;
    }

    // The fragment's triangle fan around its first vertex, numbered from `first`.
    void Fan(int first, int vertexCount)
    {
        const uint16_t f16 = static_cast<uint16_t>(first);
        for (int i = 0; i < vertexCount - 2; i++)
        {
            m_indices[m_indexCur] = static_cast<uint16_t>(f16 + m_indexBase); m_indexCur += m_indexStride;
            m_indices[m_indexCur] = static_cast<uint16_t>(static_cast<uint16_t>(first + 1) + m_indexBase + static_cast<uint16_t>(i)); m_indexCur += m_indexStride;
            m_indices[m_indexCur] = static_cast<uint16_t>(static_cast<uint16_t>(first + 2) + m_indexBase + static_cast<uint16_t>(i)); m_indexCur += m_indexStride;
            m_indexMax = m_indexCur; m_wroteIndex = true;
        }
    }

    void Finish()
    {
        At<char*>(m_mb, PtrOff[0]) = m_pos;
        At<char*>(m_mb, PtrOff[2]) = m_col;
        At<char*>(m_mb, PtrOff[3]) = m_tex;
        for (int k = 0; k < NPtr; k++)
            if (k != 0 && k != 2 && k != 3)
                At<char*>(m_mb, PtrOff[k]) += static_cast<intptr_t>(static_cast<uintptr_t>(m_written) * static_cast<uintptr_t>(intptr_t(At<int>(m_mb, StrideOff[k]))));
        // AdvanceVertex per vertex: ++current, count = max(count, current); the same after all of them.
        const int vcur = static_cast<int>(static_cast<unsigned>(At<int>(m_mb, MbVertCur)) + static_cast<unsigned>(m_written));
        At<int>(m_mb, MbVertCur) = vcur;
        if (vcur > At<int>(m_mb, MbVertCount)) At<int>(m_mb, MbVertCount) = vcur;
        At<int>(m_mb, MbIndexCur) = m_indexCur;
        if (m_wroteIndex) At<int>(m_mb, MbIndexMax) = m_indexMax;
    }

    intptr_t Written() const { return m_written; }

private:
    // Position, colour and texcoord 0 back to back in 32 bytes, and no other component in the vertex: its last 8 bytes are padding.
    static constexpr int PackedStride = g64ms::kKeptMeshStride, PackedColour = 12, PackedTexture = 16;
    void PassPacked(size_t count)
    {
        const size_t bytes = count * PackedStride;
        m_pos += bytes; m_col += bytes; m_tex += bytes;
        m_written += static_cast<intptr_t>(count);
    }
    bool TakesPackedVertices() const
    {
        if (m_posStride != PackedStride || m_colStride != PackedStride || m_texStride != PackedStride) return false;
        if (m_col != m_pos + PackedColour || m_tex != m_pos + PackedTexture) return false;
        for (int k = 0; k < NPtr; k++)
            if (k != 0 && k != 2 && k != 3 && At<int>(m_mb, StrideOff[k]) != 0) return false;
        return true;
    }

    char* m_mb;
    char *m_pos, *m_col, *m_tex;
    intptr_t m_posStride, m_colStride, m_texStride;
    uint16_t* m_indices;
    int m_indexStride;
    uint16_t m_indexBase;
    int m_indexCur, m_indexMax;
    bool m_wroteIndex = false;
    intptr_t m_written = 0;
};

// The step writes (n > 2 ? n - 2 : 0) + 2 vertices of an n-vertex fragment (the fan's n - 2 and the last two).
inline int VerticesWritten(int fragmentVertices) { return (fragmentVertices > 2 ? fragmentVertices - 2 : 0) + 2; }

// ---------------------------------------------------------------- vertex cache

// Bumped by the stub at the engine's fragment allocation, once per fragment, indexed by decal handle.
inline uint32_t g_fragmentGeneration[65536];
inline bool g_cacheOn;   // set while the allocation is hooked; game thread only
inline const g64ms::KeptVerticesApi* g_keptApi;   // null: vertices are copied
constexpr size_t FewestKept = 64;                 // vertices; fewer are copied sooner than handed over

struct DecalCache
{
    bool seen = false, built = false;
    uint16_t shadow = NoHandle, firstFragment = NoHandle;
    uint32_t generation = 0;
    float shadeInfo[8] = {};
    std::vector<CachedVertex> vertices;
    g64ms::KeptVertices* kept = nullptr;    // the same vertices for the mesh to keep, made when first drawn from the cache
    std::vector<uint16_t> indices;   // of the fragments' triangles, the decal's first vertex being 0
    int fragments = 0;
    int vertexNumbers = 0;           // what the decal moves the next one's first vertex by: the sum of the fragments' counts
};
inline std::vector<DecalCache> g_cache;

// The mesh and the draws in flight may still use the block; it goes with the last of them.
inline void DropKept(DecalCache& c)
{
    if (c.kept) g_keptApi->release(c.kept);
    c.kept = nullptr;
}
inline void ClearCache()
{
    for (DecalCache& c : g_cache) DropKept(c);
    g_cache.clear();
    g_cache.shrink_to_fit();
}

inline bool CacheMatches(const DecalCache& c, uint16_t decal, uint16_t shadow, uint16_t firstFragment, const float* info)
{
    return c.seen && c.generation == g_fragmentGeneration[decal] && c.shadow == shadow && c.firstFragment == firstFragment
        && !memcmp(c.shadeInfo, info, sizeof c.shadeInfo);
}

inline void BuildCache(DecalCache& c, uint16_t frag, const ShadeParams& p)
{
    DropKept(c);
    c.vertices.clear();
    c.indices.clear();
    c.fragments = 0;
    c.vertexNumbers = 0;
    do
    {
        char* fr = *reinterpret_cast<char**>(g_engine + RvaFragments) + size_t(frag) * FragmentSize;
        const char* v = At<char*>(fr, FragmentVertices);
        const int n = At<int>(fr, FragmentCount);
        const int written = VerticesWritten(n);
        for (int i = 0; i < written; i++, v += ShadowVertexSize) c.vertices.push_back(ShadeVertex(v, p));
        for (int i = 0; i < n - 2; i++)
            for (const int corner : { 0, i + 1, i + 2 }) c.indices.push_back(static_cast<uint16_t>(c.vertexNumbers + corner));
        c.fragments++;
        c.vertexNumbers += n;
        frag = At<uint16_t>(fr, FragmentNext);
    } while (frag != NoHandle);
    c.built = true;
}

inline int EmitCache(char* mb, DecalCache& c, int first)
{
    BuilderWriter out(mb);
    if (g_keptApi && !c.kept && c.vertices.size() >= FewestKept) c.kept = g_keptApi->make(c.vertices.data(), static_cast<int>(c.vertices.size()));
    if (c.kept && out.Keep(*g_keptApi, *c.kept)) Count(g_keptDecals, 1);
    else out.Vertices(c.vertices.data(), c.vertices.size());
    out.Triangles(c.indices.data(), static_cast<int>(c.indices.size()), first);
    out.Finish();
    Count(g_decals, 1);
    Count(g_fragments, static_cast<uint64_t>(c.fragments));
    Count(g_vertices, static_cast<uint64_t>(out.Written()));
    Count(g_cachedDecals, 1);
    return first + c.vertexNumbers;
}

// The cached answer for the decal, or nullptr when it has to be generated. Seeing a decal records
// what it was made from; the second draw with the same inputs fills the cache.
inline DecalCache* CachedDecal(uint16_t decal, uint16_t shadow, uint16_t frag, const float* info, const ShadeParams& p)
{
    if (decal >= g_cache.size()) g_cache.resize((std::max)(size_t(decal) + 1, g_cache.size() * 2));
    DecalCache& c = g_cache[decal];
    if (CacheMatches(c, decal, shadow, frag, info))
    {
        if (!c.built) BuildCache(c, frag, p);
        return &c;
    }
    c.seen = true;
    c.built = false;
    c.generation = g_fragmentGeneration[decal];
    c.shadow = shadow;
    c.firstFragment = frag;
    memcpy(c.shadeInfo, info, sizeof c.shadeInfo);
    return nullptr;
}

// ---------------------------------------------------------------- the step

inline int Fast(char* mb, uint16_t decal, int first)
{
    unsigned char* en = g_engine;
    void* mgr = *reinterpret_cast<void**>(en + RvaShadowMgr);
    char* d = *reinterpret_cast<char**>(en + RvaDecals) + size_t(decal) * DecalSize;
    alignas(16) float o[8];
    auto texInfo = reinterpret_cast<void (*)(void*, float*, uint16_t)>((*reinterpret_cast<void***>(mgr))[0x108 / 8]);
    const uint16_t shadow = At<uint16_t>(d, DecalShadow);
    texInfo(mgr, o, shadow);
    uint16_t frag = At<uint16_t>(d, DecalFirstFragment);
    if (frag == NoHandle) return first;

    const ShadeParams p = MakeShadeParams(o, *reinterpret_cast<const float*>(en + Rva255));
    if (g_cacheOn)
        if (DecalCache* c = CachedDecal(decal, shadow, frag, o, p)) return EmitCache(mb, *c, first);

    BuilderWriter out(mb);
    uint64_t fragments = 0;
    char* frags = *reinterpret_cast<char**>(en + RvaFragments);
    // Each fragment's vertices are an allocation of their own, so the walk misses the cache about once per fragment
    // (110 fragments per decal measured, docs/known-issues.md). A second cursor runs Ahead fragments in front and asks
    // for their vertices early; it reads only fragment records the walk reads anyway.
    constexpr int Ahead = 6;
    uint16_t ahead = frag;
    const auto fetchAhead = [&]
    {
        if (ahead == NoHandle) return;
        char* record = frags + size_t(ahead) * FragmentSize;
        const char* vertices = At<char*>(record, FragmentVertices);
        _mm_prefetch(vertices, _MM_HINT_T0);
        _mm_prefetch(vertices + 64, _MM_HINT_T0);
        ahead = At<uint16_t>(record, FragmentNext);
    };
    for (int i = 0; i < Ahead; i++) fetchAhead();
    do
    {
        fetchAhead();
        char* fr = frags + size_t(frag) * FragmentSize;
        const char* v = At<char*>(fr, FragmentVertices);
        const int n = At<int>(fr, FragmentCount);
        out.Fan(first, n);
        for (int i = VerticesWritten(n); i > 0; i--, v += ShadowVertexSize) out.Vertex(ShadeVertex(v, p));
        fragments++;
        first += n;
        frags = *reinterpret_cast<char**>(en + RvaFragments);
        frag = At<uint16_t>(frags + size_t(frag) * FragmentSize, FragmentNext);
    } while (frag != NoHandle);

    out.Finish();
    Count(g_decals, 1);
    Count(g_fragments, fragments);
    Count(g_vertices, static_cast<uint64_t>(out.Written()));
    return first;
}

// ---------------------------------------------------------------- installing

// nullptr when the site is the known build, else why not.
inline const char* CheckSite(const unsigned char* engine)
{
    if (memcmp(engine + RvaStep, StepCode, sizeof StepCode)) return "displacement shadow step differs from the known build (or is already rewritten)";
    return nullptr;
}

inline const char* CheckCacheSite(const unsigned char* engine)
{
    if (memcmp(engine + RvaFragmentAlloc, FragmentAllocCode, sizeof FragmentAllocCode))
        return "shadow fragment allocation differs from the known build (or is already hooked)";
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

inline void WriteAbsoluteJump(unsigned char* at, const void* target)
{
    at[0] = 0xFF; at[1] = 0x25; memset(at + 2, 0, 4);
    memcpy(at + 6, &target, 8);
}

inline unsigned char *g_stepStub, *g_cacheStub;   // where the entry jumps lead while installed

// Jump stub in mem (16 bytes, within 2 GB of engine), then the entry jump.
inline bool HookSite(unsigned char* engine, unsigned char* mem)
{
    g_engine = engine;
    WriteAbsoluteJump(mem, reinterpret_cast<void*>(&Fast));
    FlushInstructionCache(GetCurrentProcess(), mem, 14);
    g_stepStub = mem;
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, engine + RvaStep, mem);
    return Write(engine + RvaStep, jmp.bytes, sizeof jmp.bytes);
}

// nullptr when the step's entry is the engine's again, else why not (a jump that is no longer ours is left).
inline const char* Unhook(unsigned char* engine)
{
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, engine + RvaStep, g_stepStub);
    return enginepatch::RestoreWhy(enginepatch::RestoreCode(engine + RvaStep, jmp.bytes, StepCode, sizeof jmp.bytes),
                                   "the step's entry was rewritten by another module since");
}

// The generation stub in mem (CacheStubSize bytes, within 2 GB of engine). Only rax and r10 are
// used: volatile, and not arguments of the allocation (rcx, dx, r8d).
//   mov r10, g_fragmentGeneration; movzx eax, dx; inc dword [r10 + rax*4]; mov [rsp+8], rbx; jmp D8145
inline bool HookCache(unsigned char* engine, unsigned char* mem)
{
    g_engine = engine;
    unsigned char* at = mem;
    const void* table = g_fragmentGeneration;
    *at++ = 0x49; *at++ = 0xBA; memcpy(at, &table, 8); at += 8;
    *at++ = 0x0F; *at++ = 0xB7; *at++ = 0xC2;
    *at++ = 0x41; *at++ = 0xFF; *at++ = 0x04; *at++ = 0x82;
    memcpy(at, FragmentAllocCode, FragmentAllocMoved); at += FragmentAllocMoved;
    WriteAbsoluteJump(at, engine + RvaFragmentAlloc + FragmentAllocMoved);
    FlushInstructionCache(GetCurrentProcess(), mem, CacheStubSize);
    g_cacheStub = mem;
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, engine + RvaFragmentAlloc, mem);
    if (!Write(engine + RvaFragmentAlloc, jmp.bytes, sizeof jmp.bytes)) return false;
    g_cacheOn = true;
    return true;
}

// The cache goes off before the allocation stops counting: an entry checked against generations
// that no longer move could be stale. nullptr when the allocation's entry is the engine's again.
inline const char* UnhookCache(unsigned char* engine)
{
    g_cacheOn = false;
    ClearCache();
    g_keptApi = nullptr;
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, engine + RvaFragmentAlloc, g_cacheStub);
    return enginepatch::RestoreWhy(enginepatch::RestoreCode(engine + RvaFragmentAlloc, jmp.bytes, FragmentAllocCode, FragmentAllocMoved),
                                   "the fragment allocation's entry was rewritten by another module since");
}
}
