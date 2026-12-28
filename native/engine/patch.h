// What every engine hook of gThruster64 needs to patch a known build: a hash of a whole function
// to prove the build, a write into code, an absolute jump, and memory within 2 GB of a module.
#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace enginepatch
{
// A function of the known build: where it is, how long, and the FNV-1a hash of all its bytes.
struct FunctionSite
{
    size_t rva;
    size_t size;
    uint64_t hash;
};

inline uint64_t Fnv1a(const unsigned char* p, size_t n)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

inline bool MatchesBuild(const unsigned char* module, const FunctionSite& f)
{
    return Fnv1a(module + f.rva, f.size) == f.hash;
}

// A "call rel32" (E8) at rva `site` whose target is the function at rva `target`.
inline bool CallsFunction(const unsigned char* module, size_t site, size_t target)
{
    if (module[site] != 0xE8) return false;
    int rel;
    memcpy(&rel, module + site + 1, sizeof rel);
    return static_cast<ptrdiff_t>(site) + 5 + rel == static_cast<ptrdiff_t>(target);
}

inline bool WriteCode(void* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

// The 5-byte "jmp rel32" (E9) or "call rel32" (E8) at `site` that reaches `target`.
struct Rel32Instruction
{
    unsigned char bytes[5];
};
inline Rel32Instruction Rel32(unsigned char opcode, const unsigned char* site, const void* target)
{
    Rel32Instruction out = { { opcode } };
    const int32_t rel = static_cast<int32_t>(static_cast<const unsigned char*>(target) - (site + 5));
    memcpy(out.bytes + 1, &rel, sizeof rel);
    return out;
}

// Undoing one write: the original bytes go back only while the site still holds what we wrote. Another
// module (an overlay, a second injector) may have hooked the same entry since; writing over its jump would
// break it, so such a site is left as it is and reported.
enum class Restore { Done, NotOurs, Unprotect };

inline Restore RestoreCode(unsigned char* at, const void* ours, const void* original, size_t n)
{
    if (memcmp(at, ours, n)) return Restore::NotOurs;
    return WriteCode(at, original, n) ? Restore::Done : Restore::Unprotect;
}

// nullptr when every site was restored, else why not (the first failure; later sites are still tried).
inline const char* RestoreWhy(Restore r, const char* what)
{
    return r == Restore::NotOurs ? what : r == Restore::Unprotect ? "a code page could not be unprotected" : nullptr;
}

// jmp [rip+0] followed by the 8-byte target: 14 bytes.
constexpr size_t AbsoluteJumpSize = 14;
inline void WriteAbsoluteJump(unsigned char* at, const void* target)
{
    static const unsigned char op[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
    memcpy(at, op, sizeof op);
    memcpy(at + sizeof op, &target, sizeof target);
}

// A field of a shipped object, and the function in one slot (a byte offset) of its virtual table.
template <class T>
T& At(const void* base, size_t offset)
{
    return *reinterpret_cast<T*>(const_cast<char*>(static_cast<const char*>(base)) + offset);
}

template <class Function>
Function* Method(const void* object, size_t slot)
{
    return At<Function*>(At<const char*>(object, 0), slot);
}

// Executable memory below the module and within reach of a 32-bit jump from it.
inline unsigned char* AllocateNear(const unsigned char* module, size_t size)
{
    const uintptr_t home = reinterpret_cast<uintptr_t>(module) & ~uintptr_t(0xFFFF);
    for (uintptr_t d = 0x10000; d < 0x70000000; d += 0x10000)
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(home - d), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
            return static_cast<unsigned char*>(p);
    return nullptr;
}
}
