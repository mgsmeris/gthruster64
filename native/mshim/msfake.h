// What the fake material system DLL (fakems.cpp) shares with the self test (msconform.cpp).
#pragma once
#include <cstddef>
#include <cstdint>

namespace msc {

// An object with a name and a mapping size: what the fake DLL returns for an IMaterial* or ITexture*.
// Its vtable is the start of both interfaces: slot 0 GetName, slot 1 width, slot 2 height.
struct FakeNamed {
    void* const* vptr;
    const char* name;
    int width;
    int height;
};

constexpr int kFakeNamedCount = 4;
constexpr int kMaxArgs = 16;

// The slot of the hardware config the fake gives floating point arguments (a probe for the thunks).
constexpr int kFloatProbeSlot = 7;

// One call the fake DLL has served: the record code, a digest of the arguments it received and of its result.
struct FakeLogEntry {
    uint16_t code;
    uint64_t digest;
    uint64_t result;
};

extern "C" {
using FakeLogClear = void (*)();
using FakeLogCount = size_t (*)();
using FakeLogGet = bool (*)(size_t index, FakeLogEntry* out);
}

} // namespace msc
