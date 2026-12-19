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
// count once, which is where the per-vertex adds end up. Caching the generated vertices
// between frames was looked at and not done: the fragments already are the cache (built
// once when the shadow moves), each vertex is a copy plus a handful of independent float
// operations, and proving a cached copy still current would mean comparing every input,
// which costs what regenerating does. The self-test runs both on the same input and
// compares. The entry is replaced with a jump; removal writes the bytes back.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace dispshadow
{
constexpr size_t RvaStep = 0xD8980;
constexpr size_t RvaShadowMgr = 0x4D9088, RvaDecals = 0x4D7CF8, RvaFragments = 0x4D7D20, Rva255 = 0x39B8FC;
inline const unsigned char StepCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x55,
                                          0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x40, 0x0F, 0xB7, 0xC2, 0x48, 0x8B, 0xF9 };

// CMeshBuilder fields used by the step (offsets in the shipped build).
constexpr size_t MbIndexPtr = 0x118, MbIndexStride = 0x128, MbIndexMax = 0x13C, MbIndexBase = 0x140, MbIndexCur = 0x144;
constexpr size_t MbVertCount = 0x258, MbVertCur = 0x25C;
// The 12 vertex component pointers and their strides, in the order the shipped code advances them.
inline const uint16_t PtrOff[12]    = { 0x260, 0x268, 0x2B0, 0x270, 0x278, 0x280, 0x288, 0x290, 0x298, 0x2A0, 0x2A8, 0 };
inline const uint16_t StrideOff[12] = { 0x158, 0x164, 0x168, 0x170, 0x174, 0x178, 0x17C, 0x180, 0x184, 0x188, 0x18C, 0 };
constexpr int NPtr = 11;   // pos, normal, colour, texcoord 0-7

inline unsigned char* g_engine;

// What the step was given since the game started: decals, their fragments, vertices. The game thread is the only writer, so
// each is a plain load and store; the shadow report (gthruster64_dll.cpp) reads them and takes differences.
inline std::atomic<uint64_t> g_decals{0}, g_fragments{0}, g_vertices{0};

inline void Count(std::atomic<uint64_t>& total, uint64_t more)
{
    total.store(total.load(std::memory_order_relaxed) + more, std::memory_order_relaxed);
}

template <class T> inline T& At(void* p, size_t off) { return *reinterpret_cast<T*>(static_cast<char*>(p) + off); }

inline int Fast(char* mb, uint16_t decal, int first)
{
    unsigned char* en = g_engine;
    void* mgr = *reinterpret_cast<void**>(en + RvaShadowMgr);
    char* d = *reinterpret_cast<char**>(en + RvaDecals) + size_t(decal) * 0x1C;
    alignas(16) float o[8];
    auto texInfo = reinterpret_cast<void (*)(void*, float*, uint16_t)>((*reinterpret_cast<void***>(mgr))[0x108 / 8]);
    texInfo(mgr, o, At<uint16_t>(d, 0x14));
    uint16_t frag = At<uint16_t>(d, 0x16);
    if (frag == 0xFFFF) return first;

    // Only position, colour and texcoord 0 are written; the other 8 pointers are advanced
    // once at the end by (vertices x stride), the same value the per-vertex adds reach.
    char* pPos = At<char*>(mb, PtrOff[0]);
    char* pCol = At<char*>(mb, PtrOff[2]);
    char* pTex = At<char*>(mb, PtrOff[3]);
    const intptr_t sPos = At<int>(mb, StrideOff[0]), sCol = At<int>(mb, StrideOff[2]), sTex = At<int>(mb, StrideOff[3]);
    uint16_t* const ib = At<uint16_t*>(mb, MbIndexPtr);
    const int istride = At<unsigned char>(mb, MbIndexStride);
    const uint16_t ibase = At<uint16_t>(mb, MbIndexBase);
    int icur = At<int>(mb, MbIndexCur), imax = At<int>(mb, MbIndexMax);
    bool wroteIndex = false;
    intptr_t written = 0;
    uint64_t fragments = 0;

    const __m128 zero = _mm_setzero_ps(), lim = _mm_set_ss(*reinterpret_cast<const float*>(en + Rva255));
    // Texture coordinates: s * size + origin for both axes in one packed multiply and add
    // (per lane the same rounding as the scalar mulss/addss pairs).
    const __m128 tScale = _mm_setr_ps(o[2], o[3], 0.0f, 0.0f), tOrigin = _mm_setr_ps(o[0], o[1], 0.0f, 0.0f);
    const __m128 o4 = _mm_set_ss(o[4]), o5 = _mm_set_ss(o[5]), o6 = _mm_set_ss(o[6]), o7 = _mm_set_ss(o[7]);
    auto vertex = [&](const char* v)
    {
        __m128 f = _mm_mul_ss(_mm_sub_ss(_mm_load_ss(reinterpret_cast<const float*>(v + 0x14)), o4), o5);
        const __m128 st = _mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(v + 0xC)));
        const __m128 uw = _mm_add_ps(_mm_mul_ps(tScale, st), tOrigin);
        f = _mm_max_ss(f, zero);
        f = _mm_add_ss(_mm_mul_ss(f, o6), o7);
        const float fv = _mm_cvtss_f32(f), lv = _mm_cvtss_f32(lim);
        if (!(fv < lv || fv != fv)) f = lim;              // comiss f,255; jc: kept when below or unordered
        memcpy(pPos, v, 8); memcpy(pPos + 8, v + 8, 4);
        const uint32_t c = static_cast<unsigned char>(_mm_cvttss_si32(f)) * 0x01010101u;   // the byte in all four
        memcpy(pCol, &c, 4);
        _mm_store_sd(reinterpret_cast<double*>(pTex), _mm_castps_pd(uw));
        pPos += sPos; pCol += sCol; pTex += sTex;
    };

    char* frags = *reinterpret_cast<char**>(en + RvaFragments);
    // Each fragment's vertices are an allocation of their own, so the walk misses the cache about once per fragment
    // (110 fragments per decal measured, docs/known-issues.md). A second cursor runs Ahead fragments in front and asks
    // for their vertices early; it reads only fragment records the walk reads anyway.
    constexpr int Ahead = 6;
    uint16_t ahead = frag;
    const auto fetchAhead = [&]
    {
        if (ahead == 0xFFFF) return;
        char* record = frags + size_t(ahead) * 0x18;
        const char* vertices = At<char*>(record, 8);
        _mm_prefetch(vertices, _MM_HINT_T0);
        _mm_prefetch(vertices + 64, _MM_HINT_T0);
        ahead = At<uint16_t>(record, 0x12);
    };
    for (int i = 0; i < Ahead; i++) fetchAhead();
    do
    {
        fetchAhead();
        char* fr = frags + size_t(frag) * 0x18;
        const char* v = At<char*>(fr, 8);
        const int n = At<int>(fr, 0);
        const uint16_t f16 = static_cast<uint16_t>(first);
        for (int i = 0; i < n - 2; i++, v += 0x18)
        {
            vertex(v);
            ib[icur] = static_cast<uint16_t>(f16 + ibase); icur += istride;
            ib[icur] = static_cast<uint16_t>(static_cast<uint16_t>(first + 1) + ibase + static_cast<uint16_t>(i)); icur += istride;
            ib[icur] = static_cast<uint16_t>(static_cast<uint16_t>(first + 2) + ibase + static_cast<uint16_t>(i)); icur += istride;
            imax = icur; wroteIndex = true;
        }
        vertex(v);
        vertex(v + 0x18);
        written += (n > 2 ? n - 2 : 0) + 2;
        fragments++;
        first += n;
        frags = *reinterpret_cast<char**>(en + RvaFragments);
        frag = At<uint16_t>(frags + size_t(frag) * 0x18, 0x12);
    } while (frag != 0xFFFF);

    At<char*>(mb, PtrOff[0]) = pPos;
    At<char*>(mb, PtrOff[2]) = pCol;
    At<char*>(mb, PtrOff[3]) = pTex;
    for (int k = 0; k < NPtr; k++)
        if (k != 0 && k != 2 && k != 3)
            At<char*>(mb, PtrOff[k]) += static_cast<intptr_t>(static_cast<uintptr_t>(written) * static_cast<uintptr_t>(intptr_t(At<int>(mb, StrideOff[k]))));
    // AdvanceVertex per vertex: ++current, count = max(count, current); the same after all of them.
    const int vcur = static_cast<int>(static_cast<unsigned>(At<int>(mb, MbVertCur)) + static_cast<unsigned>(written));
    At<int>(mb, MbVertCur) = vcur;
    if (vcur > At<int>(mb, MbVertCount)) At<int>(mb, MbVertCount) = vcur;
    At<int>(mb, MbIndexCur) = icur;
    if (wroteIndex) At<int>(mb, MbIndexMax) = imax;
    Count(g_decals, 1);
    Count(g_fragments, fragments);
    Count(g_vertices, static_cast<uint64_t>(written));
    return first;
}

// nullptr when the site is the known build, else why not.
inline const char* CheckSite(const unsigned char* engine)
{
    if (memcmp(engine + RvaStep, StepCode, sizeof StepCode)) return "displacement shadow step differs from the known build (or is already rewritten)";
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

// Jump stub in mem (16 bytes, within 2 GB of engine), then the entry jump.
inline bool HookSite(unsigned char* engine, unsigned char* mem)
{
    g_engine = engine;
    mem[0] = 0xFF; mem[1] = 0x25; memset(mem + 2, 0, 4);
    void* fn = reinterpret_cast<void*>(&Fast); memcpy(mem + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 14);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (engine + RvaStep + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(engine + RvaStep, jmp, 5);
}

inline bool Unhook(unsigned char* engine) { return Write(engine + RvaStep, StepCode, 5); }
}
