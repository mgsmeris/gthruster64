#include "subsystem_objects.h"

namespace g64fs {
namespace {

struct GamemodeObject {
    void** vtable;
};
GamemodeObject g_object;

}   // namespace

void* createGamemodeObject(FileSystem&, void** table) {
    g_object.vtable = table;
    return &g_object;
}

}   // namespace g64fs
