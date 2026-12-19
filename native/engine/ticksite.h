// A tick in front of a call the engine makes inside a long loop, so the loop can draw a frame between two
// of its items without the loop being rewritten. The call is redirected to a small stub that runs
// Site::tick and then the call's own target with the arguments the engine set up (engine/ticksite.asm).
//
// A call site is patched only when the whole function around it matches the hash of the known build.
// Two shapes of call exist in the loops this is used on:
//   Call         E8 rel32: the call goes to a function at a known address;
//   VirtualCall  FF 90 disp32 (call [rax+disp32]): rax holds the object's vtable; the patched call is
//                E8 rel32 followed by a nop, so the engine continues at the same instruction.
// Revert puts the original bytes back. The stubs are not freed: a thread that was inside one when the
// patch was reverted must still be able to leave it.
#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "patch.h"

extern "C" void TickSiteEntry();   // ticksite.asm

namespace ticksite
{
enum class Kind : uint8_t { Call, VirtualCall };

// What the assembly reads (offsets 0, 8 and 16) and what the tick function counts.
struct Site
{
    void (*tick)(Site*);        // runs on the game thread before the call
    void* target;               // Call: the callee; VirtualCall: null
    int32_t vtableOffset;       // VirtualCall: the slot's offset in the vtable
    uint32_t reached;           // times the engine got here while a load ran
};
static_assert(offsetof(Site, target) == 8 && offsetof(Site, vtableOffset) == 16, "ticksite.asm reads these");

// A call of the known build.
struct CallSite
{
    const char* name;
    size_t rva;                          // of the call instruction
    Kind kind;
    int32_t vtableOffset;                // VirtualCall
    size_t targetRva;                    // Call
    enginepatch::FunctionSite function;  // the whole function that contains the call
};

constexpr size_t MaxSites = 8;
constexpr size_t StubBytes = 32;         // mov r11, imm64 (10) + absolute jump (14)

// Why this call is not the one the table was written for; nullptr when it is. `module` is the image
// as mapped (or read from disk with the sections laid out by RVA).
inline const char* CheckSite(const unsigned char* module, const CallSite& site)
{
    if (!enginepatch::MatchesBuild(module, site.function)) return "the function around the call differs from the known build (or is already patched)";
    const unsigned char* at = module + site.rva;
    if (site.kind == Kind::Call)
        return enginepatch::CallsFunction(module, site.rva, site.targetRva) ? nullptr : "the call does not go where it did in the known build";
    int32_t offset;
    memcpy(&offset, at + 2, sizeof offset);
    return at[0] == 0xFF && at[1] == 0x90 && offset == site.vtableOffset ? nullptr : "the virtual call is not the known one";
}

// The bytes a site is patched to, and how many replace the engine's: a call to `stub`.
inline size_t PatchedCall(const CallSite& site, const unsigned char* at, const unsigned char* stub, unsigned char (&out)[6])
{
    const int32_t rel = static_cast<int32_t>(stub - (at + 5));
    out[0] = 0xE8;
    memcpy(out + 1, &rel, sizeof rel);
    out[5] = 0x90;
    return site.kind == Kind::Call ? 5 : 6;
}

class Patches
{
public:
    // Outside a load. Checks every site first and changes nothing when one is not the known one. Returns
    // nullptr on success, else why not. `tick` runs in front of each patched call.
    const char* Apply(unsigned char* module, const CallSite* sites, size_t count, void (*tick)(Site*))
    {
        if (count_ || count > MaxSites) return "already applied";
        for (size_t i = 0; i < count; i++)
            if (const char* why = CheckSite(module, sites[i])) return why;
        if (!stubs_) stubs_ = enginepatch::AllocateNear(module, MaxSites * StubBytes);
        if (!stubs_) return "no memory within reach of the module for the stubs";
        for (size_t i = 0; i < count; i++)
        {
            Entry& e = entries_[i];
            e.spec = &sites[i];
            e.at = module + sites[i].rva;
            e.site = { tick, sites[i].kind == Kind::Call ? module + sites[i].targetRva : nullptr, sites[i].vtableOffset, 0 };
            e.stub = stubs_ + i * StubBytes;
            WriteStub(e.stub, &e.site);
            memcpy(e.original, e.at, sizeof e.original);
            unsigned char patched[6];
            e.length = PatchedCall(sites[i], e.at, e.stub, patched);
            if (!enginepatch::WriteCode(e.at, patched, e.length))
            {
                count_ = i;
                Revert();
                return "could not write the call";
            }
        }
        count_ = count;
        return nullptr;
    }

    // Restores the engine's bytes. The stubs stay: a thread that is inside one keeps its memory.
    void Revert()
    {
        for (size_t i = 0; i < count_; i++) enginepatch::WriteCode(entries_[i].at, entries_[i].original, entries_[i].length);
        count_ = 0;
    }

    size_t Count() const { return count_; }
    const CallSite& Spec(size_t i) const { return *entries_[i].spec; }
    uint32_t Reached(size_t i) const { return entries_[i].site.reached; }

private:
    struct Entry
    {
        const CallSite* spec = nullptr;
        unsigned char* at = nullptr;
        unsigned char* stub = nullptr;
        unsigned char original[6]{};
        size_t length = 0;
        Site site{};
    };

    static void WriteStub(unsigned char* stub, const Site* site)
    {
        stub[0] = 0x49;
        stub[1] = 0xBB;                                   // mov r11, imm64
        memcpy(stub + 2, &site, sizeof site);
        enginepatch::WriteAbsoluteJump(stub + 10, reinterpret_cast<const void*>(&TickSiteEntry));
    }

    Entry entries_[MaxSites];
    unsigned char* stubs_ = nullptr;
    size_t count_ = 0;
};
}
