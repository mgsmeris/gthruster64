// IVP's inverse square root for vphysics.dll, without the trip through memory.
//
// rva 6ECF0 is IVP_Fast_Math::isqrt(x, 2) (ivu_float.hxx) compiled out of line, and rva
// 6EDB0 is IVP_Inline_Math::isqrt_float (ivu_linear.cxx): float to double, isqrt, back to
// float. The collision and friction code calls isqrt_float for every normalised direction
// (mindist, friction springs, OO watchers), many thousands of times a frame, and it is a
// chain of 4 dependent Newton steps on top of a first guess built by storing 1.0 to the
// stack, overwriting its high half with an integer and loading it back as a double: the
// load cannot be forwarded from the two stores, so every call also waits on that stall.
//
// Newton() is the shipped double function with the guess built in registers: the same
// integer arithmetic and the same mulsd/subsd/addsd in the same order, so the same bits for
// every input. IsqrtFloat() is the float entry. For a positive, finite input under the
// default rounding mode it returns float(1.0 / sqrt(double(x))) (sqrtsd and divsd, both
// correctly rounded): the self-test checks every one of the 2^31 positive float inputs gives
// the same float as the shipped function. Anything else (zero, negative, infinite, NaN,
// a subnormal that DAZ turns into zero, another rounding mode) runs Newton(), the shipped
// arithmetic. Both entries are replaced with jumps; removal writes the bytes back.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <cstdint>
#include <cstring>

namespace physsqrt
{
constexpr size_t RvaIsqrt = 0x6ECF0, RvaIsqrtLen = 0xB8;      // IVP_Fast_Math::isqrt(double, 2)
constexpr size_t RvaIsqrtF = 0x6EDB0, RvaIsqrtFLen = 0x16;    // IVP_Inline_Math::isqrt_float
constexpr size_t RvaHalf = 0xEE388, RvaOne = 0xEA9B8;         // the 0.5 and 1.0 it loads
constexpr uint64_t HashIsqrt = 0xaa1abb72289fd6c4ull, HashIsqrtF = 0xb289db8a1ca16bcdull;

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// The shipped arithmetic: guess = 1.0 with its high word replaced by
// ((0x7FF00000 - hi(x)) >> 1) + 0x1FF00000 (32-bit, arithmetic shift), h = x * 0.5, then
// 4 times y = ((0.5 - (y * y) * h) + 1.0) * y.
inline double Newton(double x)
{
    const __m128d vx = _mm_set_sd(x);
    const uint32_t hi = static_cast<uint32_t>(static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_castpd_si128(vx))) >> 32);
    const int32_t g = (static_cast<int32_t>(0x7FF00000u - hi) >> 1) + 0x1FF00000;
    __m128d y = _mm_castsi128_pd(_mm_cvtsi64_si128(static_cast<int64_t>(static_cast<uint64_t>(static_cast<uint32_t>(g)) << 32)));
    const __m128d half = _mm_set_sd(0.5), one = _mm_set_sd(1.0);
    const __m128d h = _mm_mul_sd(vx, half);
    for (int i = 0; i < 4; i++)
        y = _mm_mul_sd(_mm_add_sd(_mm_sub_sd(half, _mm_mul_sd(_mm_mul_sd(y, y), h)), one), y);
    return _mm_cvtsd_f64(y);
}

inline float IsqrtFloat(float x)
{
    const __m128d d = _mm_cvtss_sd(_mm_setzero_pd(), _mm_set_ss(x));
    const uint64_t bits = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_castpd_si128(d)));
    if (bits - 1 < 0x7FEFFFFFFFFFFFFFull && (_mm_getcsr() & 0x6000) == 0)   // 0 < d < inf, round to nearest
    {
        const __m128d r = _mm_div_sd(_mm_set_sd(1.0), _mm_sqrt_sd(d, d));
        return _mm_cvtss_f32(_mm_cvtsd_ss(_mm_setzero_ps(), r));
    }
    return _mm_cvtss_f32(_mm_cvtsd_ss(_mm_setzero_ps(), _mm_set_sd(Newton(_mm_cvtsd_f64(d)))));
}

// nullptr when both entries are the known build, else why not.
inline const char* CheckSite(const unsigned char* vp)
{
    if (Fnv(vp + RvaIsqrt, RvaIsqrtLen) != HashIsqrt) return "inverse square root differs from the known build (or is already rewritten)";
    if (Fnv(vp + RvaIsqrtF, RvaIsqrtFLen) != HashIsqrtF) return "float inverse square root differs from the known build (or is already rewritten)";
    double half, one;
    memcpy(&half, vp + RvaHalf, 8); memcpy(&one, vp + RvaOne, 8);
    if (half != 0.5 || one != 1.0) return "inverse square root constants differ from the known build";
    return nullptr;
}

// Both entries are 16-byte aligned: the jump and the 3 bytes after it go in as one 8-byte
// store, so code running on another thread sees either the old entry or the new one.
inline bool Write8(unsigned char* at, const unsigned char* bytes)
{
    DWORD old;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    int64_t v; memcpy(&v, bytes, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(at), v);
    VirtualProtect(at, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    return true;
}

inline bool JumpTo(unsigned char* site, unsigned char* stub, void* fn)
{
    stub[0] = 0xFF; stub[1] = 0x25; memset(stub + 2, 0, 4); memcpy(stub + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 14);
    unsigned char e[8]; memcpy(e, site, 8);
    e[0] = 0xE9;
    const int rel = static_cast<int>(stub - (site + 5)); memcpy(e + 1, &rel, 4);
    return Write8(site, e);
}

// The original first 8 bytes of each entry.
inline const unsigned char EntryIsqrt[8] = { 0x48, 0x83, 0xEC, 0x18, 0xF2, 0x0F, 0x10, 0x25 };
inline const unsigned char EntryIsqrtF[8] = { 0x48, 0x83, 0xEC, 0x28, 0xF3, 0x0F, 0x5A, 0xC0 };

// mem: 32 executable bytes within 2 GB of vphysics.dll (two jump stubs).
inline bool HookSite(unsigned char* vp, unsigned char* mem)
{
    double (*newton)(double) = &Newton;
    float (*isqrtF)(float) = &IsqrtFloat;
    if (!JumpTo(vp + RvaIsqrtF, mem, reinterpret_cast<void*>(isqrtF))) return false;
    if (JumpTo(vp + RvaIsqrt, mem + 16, reinterpret_cast<void*>(newton))) return true;
    Write8(vp + RvaIsqrtF, EntryIsqrtF);
    return false;
}

inline bool Unhook(unsigned char* vp)
{
    const bool a = Write8(vp + RvaIsqrt, EntryIsqrt);
    return Write8(vp + RvaIsqrtF, EntryIsqrtF) && a;
}
}
