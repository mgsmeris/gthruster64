#include "game_interface.h"

namespace g64fs {
namespace {
void* g_game = nullptr;
}

void setGameInterface(void* game) { g_game = game; }
void* gameInterface() { return g_game; }

}   // namespace g64fs
