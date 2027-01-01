// A few whole instructions of shipped code replaced in place by others of the same length, with the way back.
#pragma once
#include "patch.h"

#include <array>

namespace enginepatch
{
constexpr size_t NearCallSize = 5;

class CodePatch
{
public:
    static constexpr size_t MostBytes = 16;

    // Puts "call target" at `offset` of `code` and writes all of it to `site`, which must still hold `shipped`. The call goes
    // through `stub`, AbsoluteJumpSize bytes near the module. nullptr when written, else why not.
    template <size_t Size>
    const char* WriteCall(unsigned char* site, const std::array<unsigned char, Size>& shipped, std::array<unsigned char, Size> code, size_t offset,
                          unsigned char* stub, const void* target)
    {
        static_assert(Size <= MostBytes);
        if (memcmp(site, shipped.data(), Size)) return "the code at a call differs from the known build (or is already rewritten)";
        WriteAbsoluteJump(stub, target);
        FlushInstructionCache(GetCurrentProcess(), stub, AbsoluteJumpSize);
        const Rel32Instruction call = Rel32(0xE8, site + offset, stub);
        memcpy(code.data() + offset, call.bytes, sizeof call.bytes);
        if (!WriteCode(site, code.data(), Size)) return "a code page could not be unprotected";
        memcpy(ours_, code.data(), Size);
        memcpy(original_, shipped.data(), Size);
        size_ = Size;
        site_ = site;
        return nullptr;
    }

    const char* Remove()
    {
        if (!site_) return nullptr;
        const Restore result = RestoreCode(site_, ours_, original_, size_);
        site_ = nullptr;
        return RestoreWhy(result, "another module has changed the call since");
    }
    bool Installed() const { return site_ != nullptr; }

private:
    unsigned char* site_ = nullptr;
    size_t size_ = 0;
    unsigned char ours_[MostBytes] = {}, original_[MostBytes] = {};
};

// The value of a ConVar that the engine reads through a pointer at `rva`: the number, unless a text takes its place.
inline bool ConVarIs(const void* module, size_t rva, int value)
{
    constexpr size_t Number = 0x58, Text = 0x78;
    const char* const variable = At<const char*>(module, rva);
    if (!variable) return false;
    const char* const text = At<const char*>(variable, Text);
    return !(text && *text) && At<int>(variable, Number) == value;
}
}
