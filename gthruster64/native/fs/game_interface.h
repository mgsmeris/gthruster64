// The game's own interface object, which the engine hands to the file system through slot 113 of VFileSystem022. The stock objects call
// it for the game folder, the folder of the engine's content packs and the script interface; every call here goes through the same
// vtable slots the stock DLL uses.
#pragma once

namespace g64fs {

// The slots of the game interface that the file system calls.
namespace game_slot {
constexpr int GameDirectory = 1;      // const char* folder of the game (the first MOD search path)
constexpr int LuaShared = 5;          // the script system: its slot 6 returns the interface of one script state
constexpr int ScriptHost = 7;         // the object that Gamemode slot 8 forwards its call to
constexpr int ContentDirectory = 30;  // const char* install folder that holds sourceengine\content_<game>.vpk
}   // namespace game_slot

namespace lua_shared_slot {
constexpr int GetInterface = 6;       // (state number) the interface of a script state, null when the state does not exist
}

// The object slot 113 stored; null before the engine has handed it over (and in tools that never do).
void setGameInterface(void* game);
void* gameInterface();

// Calls slot `slot` of an object that follows the MSVC x64 ABI: the object pointer is the first argument.
template <class Result, class... Arguments>
Result callVirtual(void* object, int slot, Arguments... arguments) {
    void** const vtable = *static_cast<void***>(object);
    return reinterpret_cast<Result (*)(void*, Arguments...)>(vtable[slot])(object, arguments...);
}

}   // namespace g64fs
