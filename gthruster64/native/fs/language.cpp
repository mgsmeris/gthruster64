#include "subsystem_objects.h"

namespace g64fs {
namespace {

struct LanguageObject {
    void** vtable;
};
LanguageObject g_object;

}   // namespace

void* createLanguageObject(FileSystem&, void** table) {
    g_object.vtable = table;
    return &g_object;
}

}   // namespace g64fs
