// VMaterialSystemStub001: what client.dll holds when the material system runs in stub mode. Every slot forwards to the real
// system, which client.dll is told about through SetRealMaterialSystem (slot 129).
#pragma once
#include "gmod/imaterialsystem.h"

namespace g64ms {

class StubSystem final : public IMaterialSystemStub {
public:
    explicit StubSystem(IMaterialSystem& fallback) : real_(&fallback) {}

    bool Connect(CreateInterfaceFn factory) override { return real_->Connect(factory); }
    void Disconnect() override { real_->Disconnect(); }
    void* QueryInterface(const char* interfaceName) override { return real_->QueryInterface(interfaceName); }
    InitReturnVal_t Init() override { return static_cast<::IAppSystem*>(real_)->Init(); }
    void Shutdown() override { real_->Shutdown(); }
#include "system_slots.inc"
    void SetRealMaterialSystem(IMaterialSystem* realSystem) override { if (realSystem) real_ = realSystem; }

private:
    IMaterialSystem* real_;
};

}   // namespace g64ms
