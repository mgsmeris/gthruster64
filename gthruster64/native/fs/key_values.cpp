#include "key_values.h"

#include "KeyValues.h"
#include "filesystem.h"

#include <cstring>

#include "tier0/dbg.h"

namespace g64fs {
namespace {

constexpr size_t kMaxPathIdLength = 259;
constexpr size_t kFirstLineLength = 0x80;

}   // namespace

KeyValuesFileName parseKeyValuesFileName(const char* resourceName, const char* pathIdArgument) {
    KeyValuesFileName parsed;
    parsed.name = resourceName;
    parsed.pathId = pathIdArgument;
    if (!resourceName || resourceName[0] != '/' || resourceName[1] != '/') return parsed;

    const char* cursor = resourceName + 2;
    size_t length = 0;
    while (cursor[length] && cursor[length] != '\\' && cursor[length] != '/' && length < kMaxPathIdLength) ++length;
    std::memcpy(parsed.pathIdStorage, cursor, length);
    parsed.pathIdStorage[length] = '\0';
    parsed.pathId = parsed.pathIdStorage[0] == '*' ? nullptr : parsed.pathIdStorage;
    parsed.name = cursor[length] ? cursor + length + 1 : cursor + length;
    return parsed;
}

void* newKeyValuesFromFile(void* baseFileSystem, const char* resourceName, const char* pathId) {
    KeyValues* const keyValues = new KeyValues(resourceName);
    keyValues->LoadFromFile(static_cast<IBaseFileSystem*>(baseFileSystem), resourceName, pathId);
    return keyValues;
}

bool loadKeyValuesFromFile(void* baseFileSystem, void* keyValues, const char* resourceName, const char* pathId) {
    return static_cast<KeyValues*>(keyValues)->LoadFromFile(static_cast<IBaseFileSystem*>(baseFileSystem), resourceName, pathId);
}

void deleteKeyValues(void* keyValues) {
    static_cast<KeyValues*>(keyValues)->deleteThis();
}

bool extractRootKeyName(void* mainFileSystem, void* baseFileSystem, const char* resourceName, const char* pathId, char* rootName, size_t capacity) {
    IBaseFileSystem* const files = static_cast<IBaseFileSystem*>(baseFileSystem);
    if (!files->FileExists(resourceName, pathId)) return false;
    const FileHandle_t file = files->Open(resourceName, "r", pathId);
    if (!file) return false;

    char firstLine[kFirstLineLength] = {};
    static_cast<IFileSystem*>(mainFileSystem)->ReadLine(firstLine, sizeof firstLine, file);
    files->Close(file);

    const char* text = firstLine[0] == '"' ? firstLine + 1 : firstLine;
    std::strncpy(rootName, text, capacity);
    if (capacity > 0) rootName[capacity - 1] = '\0';

    size_t length = std::strlen(rootName);
    while (length > 0 && rootName[length - 1] == '\n') rootName[--length] = '\0';
    while (length > 0 && rootName[length - 1] == '"') rootName[--length] = '\0';
    return true;
}

bool loadPathEntries(void* baseFileSystem, const char* fileName, std::vector<PathEntry>& entries) {
    KeyValues* const root = new KeyValues(fileName);
    if (!root->LoadFromFile(static_cast<IBaseFileSystem*>(baseFileSystem), fileName, "MOD")) {
        Warning("Failed to load keyvalues file %s!\n", fileName);
        root->deleteThis();
        return false;
    }
    for (KeyValues* entry = root->GetFirstSubKey(); entry; entry = entry->GetNextKey())
        entries.push_back({entry->GetName(), entry->GetString(nullptr, "")});
    root->deleteThis();
    return true;
}

bool loadKeyValueList(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, std::vector<std::string>& values) {
    KeyValues* const root = new KeyValues(rootName);
    const bool loaded = root->LoadFromFile(static_cast<IBaseFileSystem*>(baseFileSystem), fileName, pathId);
    if (loaded)
        for (KeyValues* entry = root->GetFirstSubKey(); entry; entry = entry->GetNextKey()) values.push_back(entry->GetString(nullptr, ""));
    root->deleteThis();
    return loaded;
}

bool saveKeyValueList(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, const std::vector<std::string>& values) {
    KeyValues* const root = new KeyValues(rootName);
    for (const std::string& value : values) root->CreateNewKey()->SetStringValue(value.c_str());
    const bool saved = root->SaveToFile(static_cast<IBaseFileSystem*>(baseFileSystem), fileName, pathId);
    root->deleteThis();
    return saved;
}

bool loadFlagEntries(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, std::vector<FlagEntry>& entries) {
    KeyValues* const root = new KeyValues(rootName);
    const bool loaded = root->LoadFromFile(static_cast<IBaseFileSystem*>(baseFileSystem), fileName, pathId);
    if (loaded)
        for (KeyValues* entry = root->GetFirstSubKey(); entry; entry = entry->GetNextKey()) entries.push_back({entry->GetName(), entry->GetInt(nullptr, 0)});
    root->deleteThis();
    return loaded;
}

bool saveFlagEntries(void* baseFileSystem, const char* rootName, const char* fileName, const char* pathId, const std::vector<FlagEntry>& entries) {
    KeyValues* const root = new KeyValues(rootName);
    for (const FlagEntry& entry : entries) root->SetInt(entry.name.c_str(), entry.value);
    const bool saved = root->SaveToFile(static_cast<IBaseFileSystem*>(baseFileSystem), fileName, pathId);
    root->deleteThis();
    return saved;
}

}   // namespace g64fs
