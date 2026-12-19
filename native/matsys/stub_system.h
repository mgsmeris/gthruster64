// VMaterialSystemStub001: what client.dll holds when the material system runs in stub mode. It is the stock CDummyMaterialSystem:
// most slots do nothing and return the stock's constants; the ones that look things up (finding materials and textures, the
// render context) go to the real system, which client.dll hands over through SetRealMaterialSystem (slot 129).
// The slot bodies are generated from the stock stub by gen_system_slots.py.
#pragma once
#include "gmod/imaterialsystem.h"

namespace g64ms {

class StubSystem final : public IMaterialSystemStub {
public:
    StubSystem() = default;

    // The factory Init (slot 5) returns: serves the stub under its own name, as the stock one does.
    static void* serveStub(const char* name, int* returnCode);

    bool Connect(CreateInterfaceFn) override { return true; }
    void Disconnect() override {}
    void* QueryInterface(const char*) override { return nullptr; }
    InitReturnVal_t Init() override { return INIT_OK; }
    void Shutdown() override {}
#include "system_slots.inc"
    void SetRealMaterialSystem(IMaterialSystem* realSystem) override { real_ = realSystem; }

private:
    IMaterialSystem* real_ = nullptr;
};

}   // namespace g64ms
