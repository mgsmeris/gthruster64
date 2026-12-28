// The ways a rewrite takes the place of shipped code, each with its way back: Detour, Replacement and CallPatch.
#pragma once
#include "patch.h"

namespace enginepatch
{
// One function of a known build whose entry jumps to our rewrite, while the shipped code stays callable: its first
// instructions move to a stub near the module. For rewrites that hand rare cases back to the shipped function.
class Detour
{
public:
    // `moved`: the whole instructions at the entry that go to the stub, 5 to 13 bytes without a relative address.
    // `shipped` gets the entry of the shipped function before the jump is written. nullptr when installed, else why not.
    template <class Function>
    const char* Install(unsigned char* module, const FunctionSite& site, size_t moved, Function* target, Function*& shipped)
    {
        if (!MatchesBuild(module, site)) return "the function differs from the known build (or is already rewritten)";
        // The stub is kept for the life of the process: a call may still go through it after Remove.
        if (!stub_) stub_ = AllocateNear(module, StubSize);
        if (!stub_) return "no memory near the module";
        unsigned char* const entry = module + site.rva;
        const void* const code = reinterpret_cast<const void*>(target);
        WriteAbsoluteJump(stub_, code);
        unsigned char* const trampoline = stub_ + TrampolineOffset;
        memcpy(trampoline, entry, moved);
        WriteAbsoluteJump(trampoline + moved, entry + moved);
        FlushInstructionCache(GetCurrentProcess(), stub_, StubSize);
        shipped = reinterpret_cast<Function*>(trampoline);

        memcpy(original_, entry, sizeof original_);
        ours_ = Rel32(0xE9, entry, stub_);
        if (!WriteCode(entry, ours_.bytes, sizeof ours_.bytes)) return "a code page could not be unprotected";
        at_ = entry;
        return nullptr;
    }

    const char* Remove()
    {
        if (!at_) return nullptr;
        const Restore result = RestoreCode(at_, ours_.bytes, original_, sizeof original_);
        at_ = nullptr;
        return RestoreWhy(result, "another module has hooked the function since");
    }
    bool Installed() const { return at_ != nullptr; }

private:
    static constexpr size_t TrampolineOffset = 16, StubSize = 48;
    unsigned char* stub_ = nullptr;
    unsigned char* at_ = nullptr;
    Rel32Instruction ours_ = {};
    unsigned char original_[sizeof(Rel32Instruction)] = {};
};

// One whole function replaced: its entry jumps to ours.
class Replacement
{
public:
    // nullptr when installed, else why not.
    const char* Install(unsigned char* module, const FunctionSite& site, const void* target)
    {
        if (!MatchesBuild(module, site)) return "the function differs from the known build (or is already rewritten)";
        unsigned char jump[AbsoluteJumpSize];
        WriteAbsoluteJump(jump, target);
        memcpy(original_, module + site.rva, sizeof original_);
        if (!WriteCode(module + site.rva, jump, sizeof jump)) return "a code page could not be unprotected";
        at_ = module + site.rva;
        memcpy(ours_, jump, sizeof ours_);
        return nullptr;
    }
    const char* Remove()
    {
        if (!at_) return nullptr;
        const Restore result = RestoreCode(at_, ours_, original_, sizeof ours_);
        at_ = nullptr;
        return RestoreWhy(result, "another module has hooked the function since");
    }
    bool Installed() const { return at_ != nullptr; }

private:
    unsigned char* at_ = nullptr;
    unsigned char ours_[AbsoluteJumpSize] = {}, original_[AbsoluteJumpSize] = {};
};

// One "call rel32" that goes to a rewrite, through a jump near the module.
class CallPatch
{
public:
    bool Write(unsigned char* site, unsigned char* stub, const void* target)
    {
        WriteAbsoluteJump(stub, target);
        memcpy(original_, site, sizeof original_);
        ours_ = Rel32(0xE8, site, stub);
        if (!WriteCode(site, ours_.bytes, sizeof ours_.bytes)) return false;
        site_ = site;
        return true;
    }
    const char* Remove()
    {
        if (!site_) return nullptr;
        const Restore result = RestoreCode(site_, ours_.bytes, original_, sizeof original_);
        site_ = nullptr;
        return RestoreWhy(result, "another module has changed the call since");
    }
    bool Installed() const { return site_ != nullptr; }

private:
    unsigned char* site_ = nullptr;
    Rel32Instruction ours_ = {};
    unsigned char original_[sizeof(Rel32Instruction)] = {};
};
}
