// The key-value slots of the file system interface (LoadCompiledKeyValues, LoadKeyValues, ExtractRootKeyName).
//
// The `KeyValues` objects are built with the SDK's own class (tier1/KeyValues.cpp, compiled into this DLL): the game's
// modules read and free what these slots return with their own compiled copy of the same class, so the object layout
// and the symbol table (vstdlib's KeyValuesSystem) have to be the engine's.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace g64fs {

class FileObject;

// A parsed file name argument: a "//id/" prefix of the name replaces the path ID argument, and "*" as the ID means no ID.
struct KeyValuesFileName {
    const char* name = nullptr;
    const char* pathId = nullptr;
    char pathIdStorage[260] = {};
};
KeyValuesFileName parseKeyValuesFileName(const char* resourceName, const char* pathIdArgument);

// `baseFileSystem` is the IBaseFileSystem interface pointer of this DLL's object (the second vtable).
// Slot 77: a new object, loaded from the file; returned even when the file could not be read.
void* newKeyValuesFromFile(void* baseFileSystem, const char* resourceName, const char* pathId);
// Slot 76: loads the file into `keyValues` (a KeyValues object).
bool loadKeyValuesFromFile(void* baseFileSystem, void* keyValues, const char* resourceName, const char* pathId);
// Frees an object of newKeyValuesFromFile (KeyValues::deleteThis).
void deleteKeyValues(void* keyValues);
// Slot 78: the quoted name on the first line of the file, without its quotes and line end.
bool extractRootKeyName(void* mainFileSystem, void* baseFileSystem, const char* resourceName, const char* pathId, char* rootName, size_t capacity);

// One subkey of a key-value file that holds paths (the mount.cfg layout): the key name and its string value.
struct PathEntry {
    std::string name;
    std::string value;
};
// Loads `fileName` from the MOD path ID and lists the direct subkeys of its root. False, with a warning, when the file cannot be read.
bool loadPathEntries(void* baseFileSystem, const char* fileName, std::vector<PathEntry>& entries);

// The values of the direct subkeys of the root of `fileName` under `pathId`, in file order. False when the file cannot be read.
bool loadKeyValueList(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, std::vector<std::string>& values);
// Writes a root named `rootName` with one subkey per value (the keys are numbered by the key-value class) to `fileName` under `pathId`.
bool saveKeyValueList(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, const std::vector<std::string>& values);

// A key-value file whose direct subkeys are flags: the name and integer value of each, in file order (cfg/mountdepots.txt).
struct FlagEntry {
    std::string name;
    int value;
};
bool loadFlagEntries(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, std::vector<FlagEntry>& entries);
// Writes a root named `rootName` with the entries as subkeys.
bool saveFlagEntries(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, const std::vector<FlagEntry>& entries);

}   // namespace g64fs
