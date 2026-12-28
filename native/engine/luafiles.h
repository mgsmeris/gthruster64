// The server's Lua files in the client's cache, read ahead while the map loads (switch lua_files_ahead).
//
// After the map, the engine lets the client go through the string table client_lua_files (client.dll 85970, slot 288h of the
// client's interface, called at engine B13A0). For each entry from 1 on, 84830 opens
//     cache/lua/<the first 40 hex digits of the hash>.lua        in DEFAULT_WRITE_PATH
// where the hash is the first 32 bytes of the entry's user data (85380), a SHA-256 the file also begins with. When there is no such
// file, 85E40 opens the entry's own name in MOD, then in workshop, unless the name has a ".." in it; what is still missing is
// asked of the server. Several thousand small files are opened one by one this way.
//
// The table is complete before the map load begins: the server sends its string tables before the message that raises the
// sign-on state to 3 (new), and the map is loaded in that state. At the first load step in it the names go to our file system
// (fs/files_ahead.h), which reads them on threads of its own while the game thread loads the map. The game's functions run
// unchanged and get their files from memory. A table that changes later costs a read for nothing.
//
// Nothing is patched. The code the names are taken from is compared with the known build, as another rule would only make every
// read useless. Game thread only.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "../fs/files_ahead.h"
#include "patch.h"

namespace luafiles
{
// client.dll of the December 2026 build
inline constexpr enginepatch::FunctionSite ClientCode[] = {
    { 0x85970, 0x4C6, 0xFC4D2E69F802F36Full },   // the loop over the table
    { 0x85380, 0xD8, 0x14E43B963FD5183Dull },    // the hash of an entry
    { 0x84830, 0x51D, 0x5D78FE9841FC6DA0ull },   // the file in the cache
    { 0x85E40, 0x36B, 0xC7C0B594429A32AAull },   // the file by its own name
};
constexpr int HashBytes = 32, NameBytes = 20;    // 20 bytes are 40 digits
constexpr int SignonNew = 3;

inline bool KnownClient(const unsigned char* client)
{
    for (const enginepatch::FunctionSite& site : ClientCode)
        if (!enginepatch::MatchesBuild(client, site)) return false;
    return true;
}

template <typename Fn> Fn Method(void* object, int slot) { return reinterpret_cast<Fn>((*static_cast<void***>(object))[slot]); }

// INetworkStringTable, by the slots the client's own loop calls.
struct StringTable
{
    void* table;
    int Count() const { return Method<int (*)(void*)>(table, 3)(table); }
    const char* Name(int i) const { return Method<const char* (*)(void*, int)>(table, 9)(table, i); }
    const unsigned char* UserData(int i, int& length) const { return Method<const unsigned char* (*)(void*, int, int*)>(table, 11)(table, i, &length); }
};

inline std::string CacheName(const unsigned char* hash)
{
    static constexpr char Digits[] = "0123456789abcdef";
    std::string name = "cache/lua/";
    for (int i = 0; i < NameBytes; i++)
    {
        name += Digits[hash[i] >> 4];
        name += Digits[hash[i] & 15];
    }
    return name += ".lua";
}

struct Entry { std::string cached, own; };       // `own` is empty when the client would not open it

inline std::vector<Entry> Entries(const StringTable& table)
{
    std::vector<Entry> entries;
    const int count = table.Count();
    if (count > 1) entries.reserve(static_cast<size_t>(count) - 1);
    for (int i = 1; i < count; i++)
    {
        int length = 0;
        const unsigned char* const hash = table.UserData(i, length);
        if (!hash || length < HashBytes) continue;
        const char* const name = table.Name(i);
        entries.push_back({ CacheName(hash), name && !strstr(name, "..") ? name : "" });
    }
    return entries;
}

class Reader
{
public:
    // nullptr on success, else why not. `signon` is the engine's sign-on state.
    const char* Install(HMODULE engine, const int* signon, void (*log)(const char*, ...))
    {
        const HMODULE fileSystem = GetModuleHandleW(L"filesystem_stdio.dll");
        // Asked for only where it exists: the stock file system does not know the name.
        if (!fileSystem || !GetProcAddress(fileSystem, "G64TestedBuilds")) return "the file system in use is not our own";
        const auto* const files = static_cast<const g64fs::FilesAhead*>(Interface(fileSystem, g64fs::kFilesAheadName));
        if (!files || files->size < sizeof(g64fs::FilesAhead)) return "our file system is an older one";
        tables_ = Interface(engine, "VEngineClientStringTable001");
        client_ = Interface(engine, "VEngineClient015");
        if (!tables_ || !client_) return "the engine's interfaces were not found";
        signon_ = signon;
        log_ = log;
        files_ = files;
        return nullptr;
    }
    void Remove()
    {
        End();
        files_ = nullptr;
    }

    // A step of a load begins.
    void Step()
    {
        if (!files_) return;
        const bool isNew = *signon_ == SignonNew;
        if (isNew && !wasNew_) Begin();
        wasNew_ = isNew;
    }

    // The load is over or was given up.
    void End()
    {
        wasNew_ = false;
        g64fs::FilesAheadStats s{};
        if (!files_ || !files_->end(&s)) return;
        log_("Lua files ahead: %u wanted; %u read (%.1f MB) by %u threads in %.1f s, %u of them used, %u no longer the same, %u not used; %u not there, "
             "%u opened by the game first; the used ones took %.1f s to open and read, the game waited %.2f s for them",
             s.wanted, s.read, s.bytes / 1048576.0, s.threads, s.spanMs / 1000, s.used, s.changed, s.read - s.used - s.changed, s.missing, s.askedFirst,
             s.usedMs / 1000, s.waitedMs / 1000);
    }

private:
    static void* Interface(HMODULE module, const char* name)
    {
        const auto create = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(module, "CreateInterface"));
        return create ? create(name, nullptr) : nullptr;
    }

    void Begin()
    {
        End();
        // The client does not go through the table in a game of one player.
        constexpr int SlotMaxClients = 21, SlotFindTable = 3;
        if (Method<int (*)(void*)>(client_, SlotMaxClients)(client_) == 1) return;
        void* const table = Method<void* (*)(void*, const char*)>(tables_, SlotFindTable)(tables_, "client_lua_files");
        const auto* const client = reinterpret_cast<const unsigned char*>(GetModuleHandleW(L"client.dll"));
        if (!table || !client) return;
        if (!KnownClient(client))
        {
            log_("Lua files ahead: off, client.dll differs from the known build");
            files_ = nullptr;
            return;
        }
        const std::vector<Entry> entries = Entries({ table });
        std::vector<g64fs::FileWant> wants;
        wants.reserve(entries.size());
        for (const Entry& e : entries)
            wants.push_back({ e.cached.c_str(), "DEFAULT_WRITE_PATH", e.own.empty() ? nullptr : e.own.c_str(), "MOD" });
        files_->begin(wants.data(), static_cast<uint32_t>(wants.size()));
    }

    const g64fs::FilesAhead* files_ = nullptr;
    void* tables_ = nullptr;
    void* client_ = nullptr;
    const int* signon_ = nullptr;
    void (*log_)(const char*, ...) = nullptr;
    bool wasNew_ = false;
};
}
