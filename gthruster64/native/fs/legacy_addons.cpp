#include "subsystem_objects.h"

namespace g64fs {
namespace {

struct LegacyAddonsObject {
    void** vtable;
};
LegacyAddonsObject g_object;

}   // namespace

void* createLegacyAddonsObject(FileSystem&, void** table) {
    g_object.vtable = table;
    return &g_object;
}

}   // namespace g64fs
