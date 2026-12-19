#include "stub_system.h"

#include <cstring>

#include "material_system.h"

namespace g64ms {

void* StubSystem::serveStub(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (std::strcmp(name, kMaterialSystemStubVersion) == 0) return MaterialSystem::instance().interfaceByName(name, returnCode);
    return nullptr;
}

#include "stub_slots.inc"

}   // namespace g64ms
