// SQLite in client.dll asks Windows whether a file exists, answered without opening the file.
//
// The database of the client (cl.db: sql.Query, cookies) is checked for the leftovers of a crashed program at every read and
// every write: is there a "cl.db-journal", is there a "cl.db-wal"? Nearly always there is neither. SQLite asks with
// GetFileAttributesExW, which opens the file by name through every filter driver, about 25 us each time. Entities that query the
// database when they are created did that thousands of times while joining a server.
//
// Windows has a query by name that opens nothing (NtQueryInformationByName, about 10 us). It is asked at the same moment for the
// same name and reads the same file system, so a journal left by another program is still seen at once: nothing is remembered.
// Only its plain "no such file" is used. For a file that is there, and for any other answer, the shipped call is made as before.
//
// SQLite calls Windows through a table of its own; one entry of it is changed. How the database is locked, written, flushed and
// recovered stays as it is.
#pragma once
#include <windows.h>
#include <winternl.h>

#include <atomic>
#include <type_traits>

#include "patch.h"

namespace sqlfiles
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite FileExists = { 0x489730, 0x210, 0xb40a7d88d973811cull };   // winAccess: calls through the entry below
constexpr FunctionSite FileOpen = { 0x4920E0, 0x580, 0x1b16430ceeeab4d3ull };     // winOpen: as well
constexpr size_t RvaAttributesEntry = 0x8C90F8;   // in SQLite's table: the function; the pointer before it is its name
constexpr size_t RvaAttributesCall = 0x627007;    // where the entry leads: the jump to the imported GetFileAttributesExW

constexpr NTSTATUS NameNotFound = static_cast<NTSTATUS>(0xC0000034);   // STATUS_OBJECT_NAME_NOT_FOUND
constexpr ULONG FileStatInformation = 68;                             // FILE_INFORMATION_CLASS

// FILE_STAT_INFORMATION of the Windows driver headers.
struct FileStat
{
    LARGE_INTEGER fileId, creationTime, lastAccessTime, lastWriteTime, changeTime, allocationSize, endOfFile;
    ULONG attributes, reparseTag, links;
    ACCESS_MASK effectiveAccess;
};
static_assert(sizeof(FileStat) == 72);

using AttributesFn = decltype(&GetFileAttributesExW);
struct NativeCalls
{
    NTSTATUS (NTAPI* queryByName)(OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, void*, ULONG, ULONG);
    BOOLEAN (NTAPI* toNativePath)(const wchar_t*, UNICODE_STRING*, wchar_t**, void*);
    void (NTAPI* freeString)(UNICODE_STRING*);
};

inline NativeCalls g_native;
inline AttributesFn g_shipped;
inline std::atomic<uint64_t> g_asked, g_missing;   // since the last report

inline bool SurelyMissing(const wchar_t* path)
{
    UNICODE_STRING native;
    if (!g_native.toNativePath(path, &native, nullptr, nullptr)) return false;
    OBJECT_ATTRIBUTES object;
    InitializeObjectAttributes(&object, &native, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    IO_STATUS_BLOCK io;
    FileStat stat;
    const NTSTATUS status = g_native.queryByName(&object, &io, &stat, sizeof stat, FileStatInformation);
    g_native.freeString(&native);
    return status == NameNotFound;
}

inline BOOL WINAPI AttributesOf(const wchar_t* path, GET_FILEEX_INFO_LEVELS level, void* attributes)
{
    g_asked.fetch_add(1, std::memory_order_relaxed);
    if (!SurelyMissing(path)) return g_shipped(path, level, attributes);
    g_missing.fetch_add(1, std::memory_order_relaxed);
    SetLastError(ERROR_FILE_NOT_FOUND);
    return FALSE;
}

inline bool Swap(unsigned char* client, AttributesFn from, AttributesFn to)
{
    void* const entry = client + RvaAttributesEntry;
    return InterlockedCompareExchangePointer(static_cast<void**>(entry), reinterpret_cast<void*>(to), reinterpret_cast<void*>(from)) == reinterpret_cast<void*>(from);
}

inline unsigned char* g_client;   // while installed

inline const char* Remove()
{
    if (!g_client) return nullptr;
    const bool restored = Swap(g_client, &AttributesOf, g_shipped);
    g_client = nullptr;
    return restored ? nullptr : "another module has changed the entry since";
}

// nullptr when installed, else why not.
inline const char* Install(unsigned char* client)
{
    for (const FunctionSite& site : { FileExists, FileOpen })
        if (!enginepatch::MatchesBuild(client, site)) return "SQLite's file functions differ from the known build";
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto bind = [ntdll](const char* name, auto& function)
    {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(ntdll, name));
        return function != nullptr;
    };
    if (!bind("NtQueryInformationByName", g_native.queryByName) || !bind("RtlDosPathNameToNtPathName_U", g_native.toNativePath) ||
        !bind("RtlFreeUnicodeString", g_native.freeString))
        return "this Windows has no query by name";
    if (strcmp(At<const char*>(client, RvaAttributesEntry - sizeof(char*)), "GetFileAttributesExW")) return "SQLite's table differs from the known build";
    g_shipped = reinterpret_cast<AttributesFn>(client + RvaAttributesCall);
    if (!Swap(client, g_shipped, &AttributesOf)) return "another module has changed SQLite's table";
    g_client = client;
    return nullptr;
}
}
