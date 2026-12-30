// fstest.exe: tests our filesystem_stdio.dll through its exported interface, the way the game calls it.
//
//   fstest [--dll <our filesystem_stdio.dll>] [--stock-dir <GarrysMod\bin\win64>] [--no-game] [--keep]
//
// 1. Slot behaviour on a temporary directory tree and a small VPK generated here: search paths, files,
//    listing, pack reads, writes, ReadFile / WriteFile with a CUtlBuffer, and the async reads.
// 2. The interface shape: 144 + 17 slots, the not-yet-implemented ones fail loudly and identifiably.
// 3. Conformance: one scenario is recorded against the stock DLL with the conformance harness
//    (conform/fstrace.h), replayed against ours (conform/fsreplay.h) and must show no difference.
//    ReadFile and WriteFile are part of it, with the harness' buffer (conform::UtlBufHost); the second half of
//    testConformance also compares them directly, which shows the buffer fields the replay does not look at.
//
// 4. The lookup cache against files and folders that are changed with plain Windows calls between the lookups.
//
// Exit code 0: everything passed. 1: a check failed. 3: no check failed, but a part that needs nothing but the game folder
// and the stock DLL was left out because they were not found; --no-game says that this machine has no game and gives 0
// then. A part that needs data only some installs have is listed at the end and does not change the exit code.
#include "abi.h"
#include "files_ahead.h"
#include "fixtures.h"
#include "lookup_cache.h"
#include "../gamesdk/game_memory.h"
#include "fsreplay.h"
#include "memory_files.h"
#include "fstrace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <sys/stat.h>
#include <type_traits>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fs = std::filesystem;
using namespace g64fs;

namespace {

constexpr uint16_t kInDirectoryFile = 0x7FFF;   // archive index of an entry stored behind the tree
constexpr const char* kDefaultStockDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";

int g_checks = 0;
int g_failures = 0;

void expect(bool condition, const std::string& what) {
    ++g_checks;
    if (condition) return;
    ++g_failures;
    printf("  FAIL: %s\n", what.c_str());
}

template <class A, class B>
void expectEqual(const A& actual, const B& wanted, const std::string& what) {
    ++g_checks;
    if (actual == wanted) return;
    ++g_failures;
    printf("  FAIL: %s\n", what.c_str());
}

void expectText(const std::string& actual, const std::string& wanted, const std::string& what) {
    ++g_checks;
    if (actual == wanted) return;
    ++g_failures;
    printf("  FAIL: %s: wanted \"%s\", got \"%s\"\n", what.c_str(), wanted.c_str(), actual.c_str());
}

std::string lowerCase(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

void section(const char* title) { printf("%s\n", title); }

// Parts of the run that were left out, by what they would have needed (see the exit codes above).
enum class Needs { Game, OptionalData };
std::vector<std::string> g_leftOutGame, g_leftOutOptional;
void leaveOut(Needs needs, const std::string& why) {
    printf("  SKIPPED: %s\n", why.c_str());
    (needs == Needs::Game ? g_leftOutGame : g_leftOutOptional).push_back(why);
}

// ---------------------------------------------------------------------------------------------
// The interface under test, called through the vtables.

class Api {
public:
    Api(void* main, void* base) : main_(main), base_(base) {}
    void* main() const { return main_; }
    void* base() const { return base_; }

    template <class R, class... A> R callMain(int slot, A... args) const { return conform::vcall<R>(main_, slot, args...); }
    template <class R, class... A> R callBase(int slot, A... args) const { return conform::vcall<R>(base_, slot, args...); }

    void addSearchPath(const std::string& path, const char* pathId, AddType where = AddType::ToTail) const {
        callMain<void>(slot::AddSearchPath, path.c_str(), pathId, static_cast<int>(where));
    }
    bool exists(const char* name, const char* pathId) const { return callBase<bool>(baseslot::FileExists, name, pathId); }
    unsigned sizeOf(const char* name, const char* pathId) const { return callBase<unsigned>(baseslot::SizeByName, name, pathId); }
    void* open(const char* name, const char* mode, const char* pathId) const { return callBase<void*>(baseslot::Open, name, mode, pathId); }
    void close(void* file) const { callBase<void>(baseslot::Close, file); }
    int read(void* destination, int size, void* file) const { return callBase<int>(baseslot::Read, destination, size, file); }
    int write(const void* source, int size, void* file) const { return callBase<int>(baseslot::Write, source, size, file); }
    void seek(void* file, int position, SeekOrigin origin) const { callBase<void>(baseslot::Seek, file, position, static_cast<int>(origin)); }
    unsigned tell(void* file) const { return callBase<unsigned>(baseslot::Tell, file); }
    unsigned sizeOfHandle(void* file) const { return callBase<unsigned>(baseslot::SizeByHandle, file); }
    bool atEnd(void* file) const { return callMain<bool>(slot::EndOfFile, file); }
    char* readLine(char* output, int capacity, void* file) const { return callMain<char*>(slot::ReadLine, output, capacity, file); }
    bool isDirectory(const char* name, const char* pathId) const { return callMain<bool>(slot::IsDirectory, name, pathId); }

    std::string fullPath(const char* name, const char* pathId, unsigned* type = nullptr, int filter = kFilterNone) const {
        char buffer[1024] = {};
        const char* result = callMain<const char*>(slot::RelativePathToFullPath, name, pathId, buffer, static_cast<int>(sizeof buffer), filter, type);
        return result ? std::string(result) : std::string("<null>");
    }

    std::string readAll(const char* name, const char* pathId, const char* mode = "rb") const {
        void* file = open(name, mode, pathId);
        if (!file) return "<open failed>";
        std::string content;
        char chunk[777];
        for (int got; (got = read(chunk, sizeof chunk, file)) > 0;) content.append(chunk, static_cast<size_t>(got));
        close(file);
        return content;
    }

    // All names FindFirst / FindNext return for `wildcard`, with a '/' after directories.
    std::vector<std::string> list(const char* wildcard, const char* pathId) const {
        std::vector<std::string> names;
        FindHandle handle = kInvalidFindHandle;
        for (const char* name = callMain<const char*>(slot::FindFirstEx, wildcard, pathId, &handle); name; name = callMain<const char*>(slot::FindNext, handle))
            names.push_back(std::string(name) + (callMain<bool>(slot::FindIsDirectory, handle) ? "/" : ""));
        if (handle != kInvalidFindHandle) callMain<void>(slot::FindClose, handle);
        return names;
    }

private:
    void* main_;
    void* base_;
};

// The lookup cache keeps the folders it has looked into open, and Windows lets nobody remove or rename a folder that is
// open that way (dir_cache.h). Before the test removes a folder with a call that does not go through the file system, the
// DLLs under test let go of theirs.
std::vector<const Api*> g_ourApis;
void closeCachedFolders() {
    for (const Api* api : g_ourApis) {
        const auto* cache = static_cast<const LookupCache*>(api->callMain<void*>(slot::QueryInterface, kLookupCacheName));
        cache->setEnabled(false);
        cache->setEnabled(true);
    }
}

// ---------------------------------------------------------------------------------------------
// The directory tree and the pack.

void writeFile(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

std::string patternBytes(size_t length, unsigned seed) {
    std::string bytes(length, '\0');
    uint32_t state = seed * 2654435761u + 1;
    for (char& c : bytes) {
        state = state * 1664525u + 1013904223u;
        c = static_cast<char>(state >> 24);
    }
    return bytes;
}

struct PackFileSpec {
    std::string path;            // "dir/name.ext", lower case
    std::string content;
    size_t preload;              // bytes kept in the directory file
    uint16_t archive;            // chunk file number, or VpkArchive::kInDirectoryFile
};

void appendLittleEndian(std::string& out, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>(value >> (8 * i)));
}

// Writes <prefix>_dir.vpk (version 2) and <prefix>_000.vpk, <prefix>_001.vpk for the files placed in them.
void writePack(const std::string& prefix, const std::vector<PackFileSpec>& files) {
    std::map<uint16_t, std::string> chunks;
    std::string inDirectoryData;
    // extension -> directory -> file name -> record (and preload bytes)
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> tree;
    for (const PackFileSpec& spec : files) {
        const size_t dot = spec.path.find_last_of('.');
        const size_t slash = spec.path.find_last_of('/');
        const size_t nameStart = slash == std::string::npos ? 0 : slash + 1;
        const bool hasExtension = dot != std::string::npos && dot > nameStart;
        const std::string extension = hasExtension ? spec.path.substr(dot + 1) : " ";
        const std::string name = spec.path.substr(nameStart, hasExtension ? dot - nameStart : std::string::npos);
        const std::string directory = slash == std::string::npos ? " " : spec.path.substr(0, slash);

        const std::string rest = spec.content.substr(spec.preload);
        std::string& storage = spec.archive == kInDirectoryFile ? inDirectoryData : chunks[spec.archive];
        const uint32_t offset = static_cast<uint32_t>(storage.size());
        storage += rest;

        std::string record;
        appendLittleEndian(record, 0xC0FFEE, 4);
        appendLittleEndian(record, spec.preload, 2);
        appendLittleEndian(record, spec.archive, 2);
        appendLittleEndian(record, offset, 4);
        appendLittleEndian(record, rest.size(), 4);
        appendLittleEndian(record, 0xFFFF, 2);
        record += spec.content.substr(0, spec.preload);
        tree[extension][directory][name] = record;
    }
    std::string treeBytes;
    for (const auto& [extension, directories] : tree) {
        treeBytes += extension + '\0';
        for (const auto& [directory, names] : directories) {
            treeBytes += directory + '\0';
            for (const auto& [name, record] : names) treeBytes += name + '\0' + record;
            treeBytes += '\0';
        }
        treeBytes += '\0';
    }
    treeBytes += '\0';

    std::string header;
    appendLittleEndian(header, 0x55AA1234, 4);
    appendLittleEndian(header, 2, 4);
    appendLittleEndian(header, treeBytes.size(), 4);
    appendLittleEndian(header, inDirectoryData.size(), 4);
    appendLittleEndian(header, 0, 12);
    writeFile(prefix + "_dir.vpk", header + treeBytes + inDirectoryData);
    for (const auto& [index, bytes] : chunks) {
        char suffix[16];
        snprintf(suffix, sizeof suffix, "_%03u.vpk", static_cast<unsigned>(index));
        writeFile(prefix + suffix, bytes);
    }
}

struct Tree {
    std::string root;      // "FsTest_Root" under the temp directory
    std::string loose;     // first search path
    std::string second;    // second search path, shadowed by the first
    std::string third;     // path ID THIRD
    std::string pack;      // path of test_dir.vpk
    std::string writeDir;
    std::string packModel, packBlob, packNested, packMaterial, packReadme;
    std::string mapA, mapB, mapOld, mapL4d2;   // BSP files with a zip in lump 40, see runMapScenario
};

// The files of the map pack: stored and LZMA.
std::string compressibleBytes(size_t length, unsigned seed) {
    std::string bytes(length, '\0');
    for (size_t i = 0; i < length; ++i) bytes[i] = static_cast<char>('a' + (i * 7 + seed + (i / 97) % 5) % 23);
    return bytes;
}

std::vector<fixtures::ZipEntry> mapZipEntries() {
    using fixtures::ZipMethod;
    return {
        {"materials/maps/test/a.vmt", "\"LightmappedGeneric\"\r\n{\r\n}\r\n", ZipMethod::Stored},
        {"models/test/big.mdl", compressibleBytes(150000, 1), ZipMethod::LzmaZip},
        {"sound/test/small.wav", compressibleBytes(4000, 2), ZipMethod::LzmaZip},
        {"Maps\\Test.nav", patternBytes(900, 22), ZipMethod::Stored},
        {"particles/empty.pcf", "", ZipMethod::Stored},
    };
}

// BSP files for the map pack tests: one with the full set of entries, a second with one entry, an old
// version (nothing to mount) and one in the L4D2 lump layout.
void writeMapFixtures(Tree& tree) {
    const std::string zip = fixtures::buildZip(mapZipEntries());
    tree.mapA = tree.root + "\\maps\\conform_a.bsp";
    tree.mapB = tree.root + "\\maps\\conform_b.bsp";
    tree.mapOld = tree.root + "\\maps\\conform_old.bsp";
    tree.mapL4d2 = tree.root + "\\maps\\conform_l4d2.bsp";
    writeFile(tree.mapA, fixtures::buildBsp(zip));
    writeFile(tree.mapB, fixtures::buildBsp(fixtures::buildZip({{"materials/only/b.vmt", "bee", fixtures::ZipMethod::Stored}})));
    fixtures::BspOptions old;
    old.version = 17;
    writeFile(tree.mapOld, fixtures::buildBsp(zip, old));
    fixtures::BspOptions l4d2;
    l4d2.l4d2Layout = true;
    writeFile(tree.mapL4d2, fixtures::buildBsp(zip, l4d2));
}
Tree buildTree() {
    Tree tree;
    tree.root = (fs::temp_directory_path() / ("FsTest_Root_" + std::to_string(GetCurrentProcessId()))).string();
    fs::remove_all(tree.root);
    tree.loose = tree.root + "\\Loose";
    tree.second = tree.root + "\\Second";
    tree.third = tree.root + "\\Third";
    tree.writeDir = tree.root + "\\Write";
    tree.pack = tree.root + "\\test_dir.vpk";
    fs::create_directories(tree.writeDir);

    writeFile(tree.loose + "\\a.txt", "hello\nworld\n");
    writeFile(tree.loose + "\\crlf.txt", "line1\r\nline2\r\n\r\nline4");
    writeFile(tree.loose + "\\bin.dat", patternBytes(1000, 1));
    writeFile(tree.loose + "\\big.bin", patternBytes(3 * 1024 * 1024 + 17, 2));
    writeFile(tree.loose + "\\empty.txt", "");
    writeFile(tree.loose + "\\sub\\deep.txt", "deep");
    writeFile(tree.loose + "\\sub\\other.cfg", "cfg");
    writeFile(tree.loose + "\\Mixed\\CaseFile.TXT", "case");
    writeFile(tree.second + "\\a.txt", "override-second");
    writeFile(tree.second + "\\only2.txt", "two");
    writeFile(tree.second + "\\sub\\deep.txt", "deep-second");
    writeFile(tree.third + "\\third.txt", "three");

    tree.packModel = patternBytes(5000, 3);
    tree.packBlob = patternBytes(200 * 1024, 4);
    tree.packNested = patternBytes(300, 5);
    tree.packMaterial = "\"LightmappedGeneric\"\n{\n}\n";
    tree.packReadme = "readme text";
    writePack(tree.root + "\\test", {
        {"models/a.mdl", tree.packModel, 16, 0},
        {"big/blob.bin", tree.packBlob, 0, 0},
        {"models/sub/b.vtx", tree.packNested, 0, 1},
        {"materials/x.vmt", tree.packMaterial, 8, kInDirectoryFile},
        {"readme", tree.packReadme, 0, kInDirectoryFile},
    });
    writeMapFixtures(tree);
    return tree;
}

// ---------------------------------------------------------------------------------------------
// Loading a filesystem_stdio.dll.

using CreateInterfaceFn = void* (*)(const char*, int*);

#include "fstest_fakes.inc"

struct Module {
    HMODULE handle = nullptr;
    Api* api = nullptr;
    Observer* observer = nullptr;   // what the DLL was connected to; never freed, like the Api
    std::string error;
};

// The factory the DLL under test is connected with: the engine's console is the one interface it asks for.
Observer* g_connectingObserver = nullptr;
void* consoleFactory(const char* name, int* returnCode) {
    const bool wanted = g_connectingObserver && name && std::strcmp(name, "VEngineCvar004") == 0;
    if (returnCode) *returnCode = wanted ? 0 : 1;
    return wanted ? g_connectingObserver->console.pointer() : nullptr;
}

int callGuarded(void (*function)(void*), void* argument) {
    __try {
        function(argument);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return static_cast<int>(GetExceptionCode());
    }
}

void connectAndInit(void* main) {
    conform::vcall<bool>(main, conform::M_Connect, reinterpret_cast<void*>(&consoleFactory));
    conform::vcall<int>(main, conform::M_Init);
}

bool loadModule(const std::string& dll, const std::string& dependencyDirectory, Module& out) {
    if (!dependencyDirectory.empty()) SetDllDirectoryA(dependencyDirectory.c_str());
    out.handle = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!out.handle) {
        out.error = "LoadLibrary failed, error " + std::to_string(GetLastError());
        return false;
    }
    const auto create = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(out.handle, "CreateInterface"));
    if (!create) {
        out.error = "no CreateInterface export";
        return false;
    }
    int code = 0;
    void* main = create(kMainInterfaceName, &code);
    void* base = create(kBaseInterfaceName, &code);
    if (!main || !base) {
        out.error = "CreateInterface did not serve both interfaces";
        return false;
    }
    out.observer = new Observer();
    g_connectingObserver = out.observer;
    const int exception = callGuarded(connectAndInit, main);
    g_connectingObserver = nullptr;
    out.observer->loadLog = out.observer->log.lines;
    if (exception) {
        out.error = "Connect/Init raised exception " + std::to_string(exception);
        return false;
    }
    out.api = new Api(main, base);
    return true;
}

// ---------------------------------------------------------------------------------------------
// A CUtlBuffer as the engine builds it: the overflow function grows buffers that own malloc memory.

struct TestBuffer {
    UtlBuffer buffer = {};
    std::vector<unsigned char> external;   // backing store of a fixed-size buffer

    static bool overflow(UtlBuffer* self, int size) {
        if (size < 0) return true;   // SeekPut announces its target with a negative size
        const int needed = self->put - self->offset + size;
        if (self->allocationCount >= needed) return true;
        if (self->growSize < 0) return false;
        const int capacity = std::max(needed, self->allocationCount * 2);
        auto* grown = static_cast<unsigned char*>(g64sdk::reallocateGameMemory(self->memory, static_cast<size_t>(capacity)));
        if (!grown) return false;
        self->memory = grown;
        self->allocationCount = capacity;
        return true;
    }

    // An empty buffer that grows.
    explicit TestBuffer(unsigned char flags) {
        buffer.maxPut = -1;
        buffer.flags = flags;
        buffer.growSize = 0;
        buffer.putOverflow = &overflow;
        buffer.getOverflow = &overflow;
    }
    // A fixed buffer of `capacity` bytes with `put` bytes already in it.
    TestBuffer(unsigned char flags, size_t capacity, int put) : external(capacity, 0) {
        buffer.memory = external.data();
        buffer.allocationCount = static_cast<int>(capacity);
        buffer.growSize = -1;
        buffer.put = put;
        buffer.maxPut = -1;
        buffer.flags = flags;
        buffer.putOverflow = &overflow;
        buffer.getOverflow = &overflow;
    }
    ~TestBuffer() {
        if (external.empty()) g64sdk::freeGameMemory(buffer.memory);
    }
    TestBuffer(const TestBuffer&) = delete;
    TestBuffer& operator=(const TestBuffer&) = delete;

    std::string contents() const { return std::string(reinterpret_cast<const char*>(buffer.memory), static_cast<size_t>(buffer.put)); }
};

bool readFileInto(const Api& api, const char* name, const char* pathId, UtlBuffer& buffer, int maxBytes = 0, int startingByte = 0, AllocFunc alloc = nullptr) {
    return api.callBase<bool>(baseslot::ReadFile, name, pathId, &buffer, maxBytes, startingByte, alloc);
}

// ---------------------------------------------------------------------------------------------
// 1. Behaviour.

void testSearchPaths(const Api& api, const Tree& tree) {
    section("search paths and path IDs");
    api.addSearchPath(tree.loose, "GAME");
    api.addSearchPath(tree.second, "GAME");
    api.addSearchPath(tree.second, "OTHER");
    api.addSearchPath(tree.second, "GAME");   // a duplicate must not change anything
    expectText(api.readAll("a.txt", "GAME"), "hello\nworld\n", "the first path wins");
    expectText(api.readAll("a.txt", "game"), "hello\nworld\n", "path IDs are case-insensitive");
    expectText(api.readAll("a.txt", "OTHER"), "override-second", "a path ID selects its own paths");
    expectText(api.readAll("a.txt", nullptr), "hello\nworld\n", "a null path ID searches everything in order");
    expect(api.exists("only2.txt", "GAME") && !api.exists("only2.txt", "NOPE"), "FileExists honours the path ID");
    expect(api.exists("MIXED\\casefile.txt", "GAME"), "names are case-insensitive and accept backslashes");
    expect(api.exists("./sub//deep.txt", "GAME"), "dot and repeated slashes are removed");
    expect(api.exists("../Second/only2.txt", "GAME") && api.exists("sub/../a.txt", "GAME"), "'..' resolves through the OS");
    expect(api.exists((tree.loose + "\\a.txt").c_str(), "NOPE"), "an absolute path ignores the path ID");

    expectEqual(api.sizeOf("bin.dat", "GAME"), 1000u, "Size(name)");
    expectEqual(api.sizeOf("missing.dat", "GAME"), 0u, "Size(name) of a missing file");
    expect(api.isDirectory("sub", "GAME") && !api.isDirectory("a.txt", "GAME") && !api.isDirectory("nodir", "GAME"), "IsDirectory");

    api.addSearchPath(tree.third, "THIRD");
    api.callMain<void>(slot::MarkPathIDByRequestOnly, "THIRD", true);
    expect(!api.exists("third.txt", nullptr), "a request-only path ID is skipped by a null path ID");
    expect(api.exists("third.txt", "THIRD"), "a request-only path ID is searched when named");
    api.callMain<void>(slot::MarkPathIDByRequestOnly, "THIRD", false);
    expect(api.exists("third.txt", nullptr), "and searched again once the mark is removed");
    api.callMain<void>(slot::RemoveSearchPaths, "THIRD");
    expect(!api.exists("third.txt", nullptr) && api.exists("only2.txt", "GAME"), "RemoveSearchPaths(id) removes that ID only");

    expect(api.callMain<bool>(slot::RemoveSearchPath, tree.loose.c_str(), "GAME"), "RemoveSearchPath returns true for a mounted path");
    expect(!api.callMain<bool>(slot::RemoveSearchPath, tree.loose.c_str(), "GAME"), "RemoveSearchPath returns false the second time");
    expectText(api.readAll("a.txt", "GAME"), "override-second", "after removing the first path the second shows");
    api.addSearchPath(tree.loose, "GAME", AddType::ToHead);
    expectText(api.readAll("a.txt", "GAME"), "hello\nworld\n", "PATH_ADD_TO_HEAD goes first");
}

void testFiles(const Api& api, const Tree& tree) {
    section("open, read, seek, tell, size, end of file, read line");
    void* file = api.open("a.txt", "rb", "GAME");
    expect(file != nullptr, "Open");
    expectEqual(api.sizeOfHandle(file), 12u, "Size(handle)");
    char buffer[64] = {};
    expectEqual(api.read(buffer, 5, file), 5, "Read 5");
    expectText(std::string(buffer, 5), "hello", "bytes read");
    expectEqual(api.tell(file), 5u, "Tell");
    api.seek(file, -3, SeekOrigin::Tail);
    expectEqual(api.tell(file), 9u, "Seek from the tail");
    api.seek(file, 2, SeekOrigin::Head);
    api.seek(file, 1, SeekOrigin::Current);
    expectEqual(api.tell(file), 3u, "Seek head then current");
    expectEqual(api.read(buffer, 64, file), 9, "Read stops at the end");
    expect(api.atEnd(file), "EndOfFile at the end");
    expectEqual(api.read(buffer, 4, file), 0, "Read at the end returns 0");
    api.seek(file, 0, SeekOrigin::Head);
    expect(!api.atEnd(file), "EndOfFile after rewinding");
    expect(api.readLine(buffer, sizeof buffer, file) && std::string(buffer) == "hello\n", "ReadLine keeps the newline");
    expect(api.readLine(buffer, sizeof buffer, file) && std::string(buffer) == "world\n", "ReadLine second line");
    expect(api.readLine(buffer, sizeof buffer, file) == nullptr, "ReadLine at the end returns null");
    api.close(file);
    expect(api.open("missing.txt", "rb", "GAME") == nullptr, "Open of a missing file returns null");
    FindHandle nullFind = 0;
    expect(!api.exists(nullptr, "GAME") && api.sizeOf(nullptr, "GAME") == 0 && api.open(nullptr, "rb", "GAME") == nullptr &&
               !api.callMain<bool>(slot::IsDirectory, static_cast<const char*>(nullptr), "GAME") &&
               api.callMain<const char*>(slot::FindFirst, static_cast<const char*>(nullptr), &nullFind) == nullptr && nullFind == kInvalidFindHandle,
           "a null name fails the call");

    expectText(api.readAll("crlf.txt", "GAME", "rb"), "line1\r\nline2\r\n\r\nline4", "binary mode keeps CRLF");
    expectText(api.readAll("crlf.txt", "GAME", "rt"), "line1\nline2\n\nline4", "text mode folds CRLF");
    file = api.open("crlf.txt", "rt", "GAME");
    std::string lines;
    while (api.readLine(buffer, 4, file)) lines += std::string(buffer) + "|";   // capacity 4: at most 3 characters per call
    api.close(file);
    expectText(lines, "lin|e1\n|lin|e2\n|\n|lin|e4|", "ReadLine splits at capacity - 1 characters");
    expectText(api.readAll("bin.dat", "GAME"), patternBytes(1000, 1), "binary content");
    expectEqual(api.sizeOf("empty.txt", "GAME"), 0u, "an empty file");
    file = api.open("empty.txt", "rb", "GAME");
    expect(file && api.atEnd(file) && api.read(buffer, 8, file) == 0, "reading an empty file");
    api.close(file);
    expectText(api.readAll((tree.loose + "\\sub\\deep.txt").c_str(), nullptr), "deep", "reading by absolute path");

    section("read-ahead across block boundaries");
    const std::string big = patternBytes(3 * 1024 * 1024 + 17, 2);
    file = api.open("big.bin", "rb", "GAME");
    std::string assembled;
    int step = 1;
    for (int got; (got = api.read(buffer, step, file)) > 0; step = step % 61 + 1) assembled.append(buffer, static_cast<size_t>(got));
    api.seek(file, 0, SeekOrigin::Head);
    std::string direct(big.size(), '\0');
    expectEqual(api.read(&direct[0], static_cast<int>(direct.size()), file), static_cast<int>(big.size()), "one 3 MB read");
    api.close(file);
    expect(assembled == big, "small reads of varying size reassemble the file");
    expect(direct == big, "one large read");
}

void testWrites(const Api& api, const Tree& tree) {
    section("writing");
    api.addSearchPath(tree.writeDir, "WRITE");
    void* file = api.open("out.bin", "wb", "WRITE");
    expect(file != nullptr, "Open for writing");
    expectEqual(api.write("abc\ndef\n", 8, file), 8, "Write");
    expectEqual(api.tell(file), 8u, "Tell on a written file");
    api.close(file);
    expectText(api.readAll("out.bin", "WRITE", "rb"), "abc\ndef\n", "binary write reads back");
    file = api.open("out.bin", "ab", "WRITE");
    api.write("xyz", 3, file);
    api.close(file);
    expectText(api.readAll("out.bin", "WRITE", "rb"), "abc\ndef\nxyz", "append");
    file = api.open("text.txt", "wt", "WRITE");
    api.write("one\ntwo\n", 8, file);
    api.close(file);
    expectText(api.readAll((tree.writeDir + "\\text.txt").c_str(), nullptr, "rb"), "one\r\ntwo\r\n", "text write turns LF into CRLF");
    expect(api.open("nodir\\f.bin", "wb", "WRITE") == nullptr, "no directory is created implicitly");
    expect(api.open("f.bin", "wb", "NOSUCHID") == nullptr, "writing to a path ID without a path fails");
    expect(api.open("f.bin", "r+", "WRITE") == nullptr, "update modes are refused");
}

// Addon packs are untrusted input: a broken or hostile directory file is refused when mounted, and nothing in it is served.
void testMalformedPacks(const Api& api, const Tree& tree) {
    const auto versionOneHeader = [](uint64_t treeSize) {
        std::string header;
        appendLittleEndian(header, 0x55AA1234, 4);
        appendLittleEndian(header, 1, 4);
        appendLittleEndian(header, treeSize, 4);
        return header;
    };
    std::string record;
    appendLittleEndian(record, 0, 4);        // crc
    appendLittleEndian(record, 0, 2);        // preload bytes
    appendLittleEndian(record, kInDirectoryFile, 2);
    appendLittleEndian(record, 0, 4);        // offset
    appendLittleEndian(record, 1, 4);        // length
    appendLittleEndian(record, 0xFFFF, 2);
    const auto treeWith = [&](const std::string& directory) { return std::string("txt\0", 4) + directory + '\0' + "f" + '\0' + record + std::string(3, '\0'); };

    const std::string goodTree = treeWith("dir");
    const std::string longDirectory(300, 'd');
    const std::string longTree = treeWith(longDirectory);
    const std::string cutTree = goodTree.substr(0, goodTree.size() - 10);
    const struct {
        const char* what;
        std::string bytes;
    } cases[] = {
        {"a header cut short", versionOneHeader(0).substr(0, 6)},
        {"a tree longer than the file", versionOneHeader(1000) + goodTree},
        {"a record cut short", versionOneHeader(cutTree.size()) + cutTree},
        {"a directory longer than MAX_PATH", versionOneHeader(longTree.size()) + longTree + "x"},
    };
    int index = 0;
    for (const auto& malformed : cases) {
        const std::string path = tree.root + "\\bad" + std::to_string(index++) + ".vpk";
        writeFile(path, malformed.bytes);
        api.addSearchPath(path, "BADPACK");
        expect(!api.exists("dir/f.txt", "BADPACK") && !api.exists((longDirectory + "/f.txt").c_str(), "BADPACK"), std::string("a pack with ") + malformed.what + " is not mounted");
    }

    const std::string goodPath = tree.root + "\\good.vpk";
    writeFile(goodPath, versionOneHeader(goodTree.size()) + goodTree + "x");
    api.addSearchPath(goodPath, "BADPACK");
    expectText(api.readAll("dir/f.txt", "BADPACK"), "x", "the same pack, well formed, serves its file");
    api.callMain<void>(slot::RemoveSearchPaths, "BADPACK");

    const std::string emptyPath = tree.root + "\\empty.vpk";
    writeFile(emptyPath, versionOneHeader(0));
    api.addSearchPath(emptyPath, "BADPACK");
    expect(api.callMain<bool>(slot::IsDirectory, "", "BADPACK") && !api.exists("dir/f.txt", "BADPACK"), "a pack with an empty tree mounts with no files");
    api.callMain<void>(slot::RemoveSearchPaths, "BADPACK");
}

void testPack(const Api& api, const Tree& tree) {
    section("VPK");
    api.addSearchPath(tree.pack, "GAME");
    const std::string model = tree.packModel;
    expectText(api.readAll("models/a.mdl", "GAME"), model, "whole entry (preload + chunk)");
    expectText(api.readAll("MODELS\\A.MDL", "GAME"), model, "lookup ignores case and separators");
    expectText(api.readAll("models/sub/b.vtx", "GAME"), tree.packNested, "entry in the second chunk file");
    expectText(api.readAll("materials/x.vmt", "GAME"), tree.packMaterial, "entry with preload bytes whose data is in the directory file");
    expectText(api.readAll("readme", "GAME"), tree.packReadme, "entry without extension in the root directory");
    expectText(api.readAll("big/blob.bin", "GAME"), tree.packBlob, "a large entry");
    expectEqual(api.sizeOf("models/a.mdl", "GAME"), 5000u, "Size of a pack entry counts the preload bytes");

    void* file = api.open("models/a.mdl", "rb", "GAME");
    char buffer[64];
    api.seek(file, 10, SeekOrigin::Head);
    expectEqual(api.read(buffer, 12, file), 12, "a read that crosses the preload boundary");
    expectText(std::string(buffer, 12), model.substr(10, 12), "its bytes");
    api.seek(file, -4, SeekOrigin::Tail);
    expectEqual(api.read(buffer, 64, file), 4, "read at the end of an entry");
    expect(api.atEnd(file), "EndOfFile on a pack entry");
    api.close(file);

    expect(api.isDirectory("models", "GAME") && api.isDirectory("models/sub", "GAME") && !api.isDirectory("models/a.mdl", "GAME"), "IsDirectory in a pack, including implied parents");
    const std::vector<std::string> models = api.list("models/*", "GAME");
    expect(std::set<std::string>(models.begin(), models.end()) == std::set<std::string>({"a.mdl", "sub/"}), "listing a pack directory");
    expectText(api.fullPath("models/a.mdl", "GAME"), tree.root + "\\test.vpk\\models\\a.mdl", "full path of a pack file: the pack's name without _dir");
    unsigned type = 99;
    api.fullPath("models/a.mdl", "GAME", &type);
    expectEqual(type, static_cast<unsigned>(kPathNormal), "a VPK file is PATH_IS_NORMAL");
    expectText(api.fullPath("models/a.mdl", "GAME", nullptr, kFilterCullPack), tree.root + "\\test.vpk\\models\\a.mdl", "FILTER_CULLPACK does not skip a VPK");
    expectText(api.fullPath("a.txt", "GAME", nullptr, kFilterCullNonPack), "<null>", "FILTER_CULLNONPACK skips loose paths");
    expectText(api.fullPath("a.txt", "GAME"), lowerCase(tree.loose + "\\a.txt"), "full path of a loose file is lower case");
    expectText(api.fullPath("sub", "GAME"), lowerCase(tree.loose + "\\sub"), "a loose directory has a full path too");
    expectText(api.fullPath("models", "GAME"), "<null>", "a pack directory has none");
    type = 99;
    api.fullPath("missing.txt", "GAME", &type);
    expectEqual(type, 0u, "the path type is cleared when nothing is found");

    char relative[256];
    expect(api.callMain<bool>(slot::FullPathToRelativePath, (tree.loose + "\\Mixed\\CaseFile.TXT").c_str(), relative, 256) && std::string(relative) == "mixed\\casefile.txt", "FullPathToRelativePath: lower case, backslashes");
    expect(!api.callMain<bool>(slot::FullPathToRelativePath, (tree.root + "\\elsewhere.txt").c_str(), relative, 256) && std::string(relative) == tree.root + "\\elsewhere.txt", "outside the search paths it fails and leaves the input in the output");
    expect(api.callMain<bool>(slot::FullPathToRelativePath, (tree.loose + "\\").c_str(), relative, 256) && relative[0] == 0, "the search path itself with a trailing slash is the empty relative path");
    expect(api.callMain<bool>(slot::RemoveSearchPath, tree.pack.c_str(), "GAME") && !api.exists("models/a.mdl", "GAME"), "unmounting a pack");
    api.addSearchPath(tree.pack, "GAME");
    testMalformedPacks(api, tree);
}

void testFind(const Api& api, const Tree&) {
    section("FindFirst / FindNext");
    auto asSet = [](const std::vector<std::string>& names) { return std::set<std::string>(names.begin(), names.end()); };
    expect(asSet(api.list("sub/*", "GAME")) == std::set<std::string>({"./", "../", "deep.txt", "other.cfg"}), "directory listing, a name in two paths appears once, dot entries included");
    expect(asSet(api.list("*.txt", "GAME")) == std::set<std::string>({"a.txt", "crlf.txt", "empty.txt", "only2.txt"}), "wildcard over several paths");
    expect(asSet(api.list("sub/*.cfg", "GAME")) == std::set<std::string>({"other.cfg"}), "wildcard in a subdirectory");
    expect(api.list("*.nothing", "GAME").empty(), "no match");
    const std::vector<std::string> all = api.list("*", "GAME");
    expect(std::find(all.begin(), all.end(), "sub/") != all.end() && std::find(all.begin(), all.end(), "models/") != all.end(), "directories are listed with their flag, packs included");
    expect(std::count(all.begin(), all.end(), "./") == 1 && std::count(all.begin(), all.end(), "../") == 1, "dot entries come once, however many paths have them");
    FindHandle handle = 0;
    const char* first = api.callMain<const char*>(slot::FindFirst, "a.t?t", &handle);
    expect(first && std::string(first) == "a.txt", "FindFirst, '?' wildcard");
    api.callMain<void>(slot::FindClose, handle);
}

void testBufferTransfers(const Api& api, const Tree& tree) {
    section("ReadFile / WriteFile with a CUtlBuffer (ours)");
    TestBuffer growing(0);
    expect(readFileInto(api, "bin.dat", "GAME", growing.buffer), "ReadFile into a growing buffer");
    expectText(growing.contents(), patternBytes(1000, 1), "its bytes");
    expectEqual(growing.buffer.put, 1000, "put after the read");

    TestBuffer text(UtlBuffer::kText);
    expect(readFileInto(api, "crlf.txt", "GAME", text.buffer), "ReadFile into a text buffer");
    expectText(text.contents(), "line1\nline2\n\nline4", "a text buffer reads in text mode");
    expectEqual(text.buffer.memory[text.buffer.put], static_cast<unsigned char>(0), "and is zero-terminated");
    TestBuffer crlf(UtlBuffer::kText | UtlBuffer::kContainsCrlf);
    readFileInto(api, "crlf.txt", "GAME", crlf.buffer);
    expectText(crlf.contents(), "line1\r\nline2\r\n\r\nline4", "a text buffer that contains CRLF reads in binary mode");

    TestBuffer limited(0);
    expect(readFileInto(api, "bin.dat", "GAME", limited.buffer, 100, 50), "ReadFile with a limit and a start");
    expectText(limited.contents(), patternBytes(1000, 1).substr(50, 100), "the limited bytes");
    TestBuffer appended(0, 4096, 3);
    appended.external[0] = 'x';
    expect(readFileInto(api, "a.txt", "GAME", appended.buffer), "ReadFile appends at the put position");
    expectText(appended.contents(), std::string("x\0\0", 3) + "hello\nworld\n", "after the existing bytes");
    TestBuffer missing(0);
    expect(!readFileInto(api, "missing.dat", "GAME", missing.buffer), "ReadFile of a missing file returns false");
    TestBuffer empty(0);
    expect(readFileInto(api, "empty.txt", "GAME", empty.buffer) && empty.buffer.put == 0, "ReadFile of an empty file is true and adds nothing");
    TestBuffer tooSmall(0, 10, 0);
    expect(!readFileInto(api, "bin.dat", "GAME", tooSmall.buffer), "a fixed buffer that is too small fails instead of overrunning");

    static std::vector<std::string> allocatedFor;
    static std::vector<void*> allocations;
    AllocFunc allocator = [](const char* name, unsigned bytes) -> void* {
        allocatedFor.push_back(std::string(name) + ":" + std::to_string(bytes));
        allocations.push_back(g64sdk::allocateGameMemory(bytes + 1));
        return allocations.back();
    };
    TestBuffer custom(0);
    expect(readFileInto(api, "bin.dat", "GAME", custom.buffer, 0, 0, allocator), "ReadFile with an allocator");
    expect(allocatedFor.size() == 1 && allocatedFor[0] == "bin.dat:1000", "the allocator got the name and the size");
    expect(custom.buffer.memory == allocations.back() && custom.buffer.growSize < 0 && custom.buffer.put == 1000, "the buffer adopts that memory");
    g64sdk::freeGameMemory(allocations.back());
    custom.buffer.memory = nullptr;

    TestBuffer out(0);
    const std::string payload = patternBytes(777, 9);
    out.buffer.memory = static_cast<unsigned char*>(g64sdk::allocateGameMemory(payload.size()));
    std::memcpy(out.buffer.memory, payload.data(), payload.size());
    out.buffer.allocationCount = static_cast<int>(payload.size());
    out.buffer.put = static_cast<int>(payload.size());
    expect(api.callBase<bool>(baseslot::WriteFile, "written.bin", "WRITE", &out.buffer), "WriteFile");
    expectText(api.readAll((tree.writeDir + "\\written.bin").c_str(), nullptr), payload, "its bytes");
    TestBuffer textOut(UtlBuffer::kText, 64, 0);
    std::memcpy(textOut.buffer.memory, "a\nb\n", 4);
    textOut.buffer.put = 4;
    expect(api.callBase<bool>(baseslot::WriteFile, "written.txt", "WRITE", &textOut.buffer), "WriteFile of a text buffer");
    expectText(api.readAll((tree.writeDir + "\\written.txt").c_str(), nullptr), "a\r\nb\r\n", "a text buffer is written in text mode");
    expect(!api.callBase<bool>(baseslot::WriteFile, "x.bin", "NOSUCHID", &textOut.buffer), "WriteFile to a missing path ID returns false");

    section("ReadToBuffer");
    void* file = api.open("a.txt", "rb", "GAME");
    TestBuffer toBuffer(0);
    api.seek(file, 6, SeekOrigin::Head);
    expect(api.callMain<bool>(slot::ReadToBuffer, file, &toBuffer.buffer, 0, static_cast<AllocFunc>(nullptr)), "ReadToBuffer");
    expectText(toBuffer.contents(), "world\n", "reads what is left of the file");
    expectEqual(api.tell(file), 12u, "and leaves the position after it");
    api.close(file);
}

struct CallbackLog {
    std::atomic<int> calls{0};
    std::atomic<int> lastBytes{-1};
    std::atomic<int> lastStatus{99};
    std::atomic<void*> lastContext{nullptr};
    std::atomic<void*> lastData{nullptr};
    std::atomic<int> firstByte{-1};   // the first byte at request.data when the callback ran
};
CallbackLog g_callbacks;

void recordCallback(const FileAsyncRequest& request, int bytesRead, AsyncStatus status) {
    g_callbacks.lastBytes = bytesRead;
    g_callbacks.lastStatus = static_cast<int>(status);
    g_callbacks.lastContext = request.context;
    g_callbacks.lastData = request.data;
    g_callbacks.firstByte = request.data && bytesRead > 0 ? static_cast<unsigned char>(*static_cast<const char*>(request.data)) : -1;
    ++g_callbacks.calls;
}

FileAsyncRequest makeRequest(const char* name, unsigned flags, const char* pathId = "GAME") {
    FileAsyncRequest request = {};
    request.fileName = name;
    request.flags = flags;
    request.pathId = pathId;
    request.specificFile = reinterpret_cast<void*>(0xFFFF);
    return request;
}

int asyncRead(const Api& api, const FileAsyncRequest& request, void** control) {
    return api.callMain<int>(slot::AsyncReadMultiple, &request, 1, control);
}

int finishJob(const Api& api, void* control, bool wait = true) { return api.callMain<int>(slot::AsyncFinish, control, wait); }

constexpr int kOk = static_cast<int>(AsyncStatus::Ok);

void testAsync(const Api& api, const Tree& tree) {
    section("async reads");
    void* control = nullptr;
    FileAsyncRequest request = makeRequest("bin.dat", kAsyncAllocNoFree);
    expectEqual(asyncRead(api, request, &control), kOk, "AsyncReadMultiple, flag 1");
    expect(control != nullptr, "returns a control");
    expectEqual(finishJob(api, control), kOk, "AsyncFinish waits");
    void* data = nullptr;
    int size = 0;
    expectEqual(api.callMain<int>(slot::AsyncGetResult, control, &data, &size), kOk, "AsyncGetResult");
    expect(size == 1000 && data && std::memcmp(data, patternBytes(1000, 1).data(), 1000) == 0, "the data");
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);

    // The engine releases a loaded sound's control a second time as null; every handle slot takes null as stock does.
    api.callMain<void>(slot::AsyncRelease, static_cast<void*>(nullptr));
    api.callMain<void>(slot::AsyncAddRef, static_cast<void*>(nullptr));
    expectEqual(api.callMain<int>(slot::AsyncFinish, static_cast<void*>(nullptr), true), -5, "AsyncFinish of null fails");
    expectEqual(api.callMain<int>(slot::AsyncStatus, static_cast<void*>(nullptr)), -5, "AsyncStatus of null fails");
    expectEqual(api.callMain<int>(slot::AsyncAbort, static_cast<void*>(nullptr)), -5, "AsyncAbort of null fails");
    expectEqual(api.callMain<int>(slot::AsyncGetResult, static_cast<void*>(nullptr), &data, &size), -5, "AsyncGetResult of null fails");
    expect(!data && size == 0, "AsyncGetResult of null clears its outputs");

    request = makeRequest("models/a.mdl", kAsyncAllocNoFree | kAsyncSync | kAsyncNullTerminate);
    control = nullptr;
    expectEqual(asyncRead(api, request, &control), kOk, "synchronous request (flag 5 plus terminator) finishes at once");
    expectEqual(finishJob(api, control, false), kOk, "its status is already final");
    api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    expect(size == 5000 && std::memcmp(data, tree.packModel.data(), 5000) == 0 && static_cast<char*>(data)[5000] == '\0', "pack entry read, null-terminated");
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);

    std::vector<char> own(100, 'z');
    request = makeRequest("bin.dat", kAsyncSync);
    request.data = own.data();
    request.offset = 900;
    request.bytes = 60;
    request.callback = &recordCallback;
    request.context = &own;
    g_callbacks.calls = 0;
    control = nullptr;
    asyncRead(api, request, &control);
    expect(g_callbacks.calls == 1 && g_callbacks.lastBytes == 60 && g_callbacks.lastStatus == kOk && g_callbacks.lastContext == &own, "the callback gets the byte count, status and context");
    expect(std::memcmp(own.data(), patternBytes(1000, 1).data() + 900, 60) == 0 && own[60] == 'z', "a caller buffer, offset and length");
    expect(g_callbacks.lastData == own.data() && g_callbacks.firstByte == static_cast<unsigned char>(own[0]), "the callback sees request.data: the caller's buffer, already filled");
    api.callMain<void>(slot::AsyncRelease, control);

    request = makeRequest("bin.dat", kAsyncAllocNoFree);
    request.callback = &recordCallback;
    g_callbacks.calls = 0;
    g_callbacks.lastData = nullptr;
    control = nullptr;
    asyncRead(api, request, &control);
    finishJob(api, control);
    for (int wait = 0; wait < 1000 && g_callbacks.calls == 0; ++wait) Sleep(1);
    api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    expect(g_callbacks.calls == 1 && g_callbacks.lastBytes == 1000 && g_callbacks.lastData == data && data != nullptr,
           "the callback of an allocating read sees request.data: the buffer the read allocated, and its byte count");
    expect(g_callbacks.firstByte == static_cast<unsigned char>(patternBytes(1000, 1)[0]), "with the data already in it");
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);

    request = makeRequest("big/blob.bin", 0);
    request.offset = 12345;
    request.bytes = 70000;
    control = nullptr;
    asyncRead(api, request, &control);
    expectEqual(finishJob(api, control), kOk, "async read with an offset into a pack");
    api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    expect(size == 70000 && std::memcmp(data, tree.packBlob.data() + 12345, 70000) == 0, "its bytes");
    api.callMain<void>(slot::AsyncRelease, control);

    request = makeRequest("missing.dat", 0);
    control = nullptr;
    asyncRead(api, request, &control);
    expectEqual(finishJob(api, control), static_cast<int>(AsyncStatus::FileOpen), "a missing file ends with FSASYNC_ERR_FILEOPEN");
    expectEqual(api.callMain<int>(slot::AsyncGetResult, control, &data, &size), static_cast<int>(AsyncStatus::FileOpen), "and GetResult says so");
    expect(data == nullptr && size == 0, "without data");
    api.callMain<void>(slot::AsyncRelease, control);

    request = makeRequest("a.txt", kAsyncSync);
    request.bytes = -1;
    control = nullptr;
    expectEqual(asyncRead(api, request, &control), kOk, "existence test");
    api.callMain<void>(slot::AsyncRelease, control);

    expectEqual(finishJob(api, nullptr), static_cast<int>(AsyncStatus::Failure), "AsyncFinish of a null control");
    expectEqual(api.callMain<int>(slot::AsyncStatus, nullptr), static_cast<int>(AsyncStatus::Failure), "AsyncStatus of a null control");
    data = &control;
    size = 7;
    expectEqual(api.callMain<int>(slot::AsyncGetResult, nullptr, &data, &size), static_cast<int>(AsyncStatus::Failure), "AsyncGetResult of a null control");
    expect(data == nullptr && size == 0, "clears its outputs");

    section("async: many requests, priorities, abort, finish-all");
    constexpr int kJobs = 300;
    std::vector<void*> controls(kJobs, nullptr);
    std::vector<FileAsyncRequest> requests;
    const char* names[] = {"big.bin", "bin.dat", "models/a.mdl", "big/blob.bin", "sub/deep.txt", "readme"};
    for (int i = 0; i < kJobs; ++i) {
        requests.push_back(makeRequest(names[i % 6], kAsyncAllocNoFree));
        requests.back().priority = i % 5;
    }
    expectEqual(api.callMain<int>(slot::AsyncReadMultiple, requests.data(), kJobs, controls.data()), kOk, "300 requests in one call");
    api.callMain<void>(slot::AsyncFinishAll, 0);
    int good = 0;
    for (int i = 0; i < kJobs; ++i) {
        expectEqual(api.callMain<int>(slot::AsyncStatus, controls[i]), kOk, "every job is final after AsyncFinishAll");
        api.callMain<int>(slot::AsyncGetResult, controls[i], &data, &size);
        const std::string wanted = i % 6 == 0 ? patternBytes(3 * 1024 * 1024 + 17, 2) : i % 6 == 1 ? patternBytes(1000, 1) : i % 6 == 2 ? tree.packModel
                                 : i % 6 == 3 ? tree.packBlob : i % 6 == 4 ? std::string("deep") : tree.packReadme;
        if (static_cast<size_t>(size) == wanted.size() && std::memcmp(data, wanted.data(), wanted.size()) == 0) ++good;
        api.callMain<void>(slot::FreeOptimalReadBuffer, data);
        api.callMain<void>(slot::AsyncRelease, controls[i]);
    }
    expectEqual(good, kJobs, "all 300 results are correct");

    request = makeRequest("big.bin", kAsyncAllocNoFree);
    std::vector<void*> aborted(40, nullptr);
    for (void*& each : aborted) asyncRead(api, request, &each);
    for (void* each : aborted) api.callMain<int>(slot::AsyncAbort, each);
    int abortedCount = 0, completed = 0;
    for (void* each : aborted) {
        const int status = finishJob(api, each);
        if (status == static_cast<int>(AsyncStatus::Aborted)) ++abortedCount;
        else if (status == kOk) {
            ++completed;
            api.callMain<int>(slot::AsyncGetResult, each, &data, &size);
            api.callMain<void>(slot::FreeOptimalReadBuffer, data);
        }
        api.callMain<void>(slot::AsyncRelease, each);
    }
    expectEqual(abortedCount + completed, 40, "an aborted job ends aborted or, if it was already done, complete");
    expect(abortedCount > 0, "at least one of 40 queued big reads was caught by AsyncAbort");

    control = nullptr;
    request = makeRequest("bin.dat", kAsyncAllocNoFree);
    asyncRead(api, request, &control);
    api.callMain<void>(slot::AsyncAddRef, control);
    api.callMain<void>(slot::AsyncRelease, control);
    expectEqual(finishJob(api, control), kOk, "a control stays valid while a reference is held");
    api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);

    request = makeRequest("bin.dat", kAsyncFreeDataPtr);
    request.data = own.data();
    expect(asyncRead(api, request, nullptr) != kOk, "FREEDATAPTR with a caller buffer is refused");
}

void testThreads(const Api& api, const Tree&) {
    section("concurrent use");
    std::atomic<int> wrong{0};
    const std::string expectedBin = patternBytes(1000, 1);
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 300; ++i) {
                if (api.readAll("bin.dat", "GAME") != expectedBin) ++wrong;
                if (api.readAll("models/a.mdl", "GAME").size() != 5000) ++wrong;
                if (!api.exists("sub/deep.txt", "GAME")) ++wrong;
                if ((i + t) % 50 == 0) {
                    api.callMain<void>(slot::AddSearchPath, (std::string(".\\") + std::to_string(t)).c_str(), "TEMPORARY", static_cast<int>(AddType::ToTail));
                    api.callMain<void>(slot::RemoveSearchPaths, "TEMPORARY");
                }
                if (api.list("sub/*", "GAME").size() != 4) ++wrong;
            }
        });
    for (std::thread& thread : threads) thread.join();
    expectEqual(wrong.load(), 0, "8 threads reading, listing and editing search paths");
}

// ---------------------------------------------------------------------------------------------
// GMA addons and map packs.

// The whole file through an asynchronous read with flag 1, or a description of the failure.
std::string asyncReadAll(const Api& api, const char* name, const char* pathId) {
    void* control = nullptr;
    const int submitted = asyncRead(api, makeRequest(name, kAsyncAllocNoFree, pathId), &control);
    if (!control) return "<submit " + std::to_string(submitted) + ">";
    finishJob(api, control);
    void* data = nullptr;
    int size = 0;
    const int status = api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    std::string result = status == kOk ? std::string(static_cast<const char*>(data), static_cast<size_t>(size)) : "<status " + std::to_string(status) + ">";
    if (data) api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);
    return result;
}

// Mounts `bytes` as a pack under a path ID of its own and reports whether it serves `probe`.
bool mountsAndServes(const Api& api, const Tree& tree, const std::string& fileName, const std::string& bytes, const char* probe) {
    const std::string path = tree.root + "\\" + fileName;
    writeFile(path, bytes);
    api.addSearchPath(path, "BADPACK");
    const bool served = api.exists(probe, "BADPACK");
    api.callMain<void>(slot::RemoveSearchPaths, "BADPACK");
    return served;
}

void testGma(const Api& api, const Tree& tree) {
    section("GMA");
    const std::string lua = "print('hello')\r\nreturn 1\r\n";
    const std::string model = patternBytes(70000, 11);
    const std::string sound = patternBytes(300, 12);
    const std::string gmaPath = tree.root + "\\addon.gma";
    writeFile(gmaPath, fixtures::buildGma({{"lua/autorun/test.lua", lua},
                                           {"Models\\Props\\Box.MDL", model},
                                           {"sound/a/b/c.wav", sound},
                                           {"empty.txt", ""},
                                           {"a.txt", "from the addon"},
                                           {"sub/deep.txt", "from the addon"}}));
    api.addSearchPath(gmaPath, "GMA");
    expectText(api.readAll("lua/autorun/test.lua", "GMA"), lua, "a file of the addon");
    expectText(api.readAll("MODELS/props/box.mdl", "GMA"), model, "a name stored with backslashes and capitals is found in any case");
    expectText(api.readAll("sound/a/b/c.wav", "GMA"), sound, "a file in nested directories");
    expectText(api.readAll("lua/autorun/test.lua", "GMA", "rt"), "print('hello')\nreturn 1\n", "text mode turns CRLF into LF");
    expectEqual(api.sizeOf("models/props/box.mdl", "GMA"), 70000u, "Size of an addon file");
    expect(api.exists("empty.txt", "GMA") && api.sizeOf("empty.txt", "GMA") == 0 && api.readAll("empty.txt", "GMA").empty(), "an empty file");
    expect(!api.exists("lua/autorun/test.lua", "OTHERID") && !api.exists("missing.txt", "GMA"), "path IDs and missing names");
    expect(api.isDirectory("models/props", "GMA") && api.isDirectory("sound/a", "GMA") && !api.isDirectory("sound/a/b/c.wav", "GMA"), "IsDirectory, implied parents included");
    const std::vector<std::string> root = api.list("*", "GMA");
    expect(std::set<std::string>(root.begin(), root.end()) == std::set<std::string>({"empty.txt", "a.txt", "lua/", "models/", "sound/", "sub/"}), "listing the root of an addon");
    expectText(api.fullPath("sound/a/b/c.wav", "GMA"), gmaPath + "\\sound\\a\\b\\c.wav", "the full path of an addon file: the addon file, then the entry");
    unsigned type = 99;
    api.fullPath("sound/a/b/c.wav", "GMA", &type);
    expectEqual(type, static_cast<unsigned>(kPathNormal), "an addon file is PATH_IS_NORMAL");

    void* file = api.open("models/props/box.mdl", "rb", "GMA");
    char buffer[64];
    api.seek(file, 69990, SeekOrigin::Head);
    expectEqual(api.read(buffer, 64, file), 10, "a read at the end of an addon file");
    expectText(std::string(buffer, 10), model.substr(69990), "its bytes");
    expect(api.atEnd(file), "EndOfFile on an addon file");
    api.close(file);

    expectText(asyncReadAll(api, "models/props/box.mdl", "GMA"), model, "an asynchronous read of an addon file");
    expectText(asyncReadAll(api, "empty.txt", "GMA"), "", "an asynchronous read of an empty addon file");

    // The addon's position among the search paths decides which a.txt wins.
    expectText(api.readAll("a.txt", "GAME"), "hello\nworld\n", "a loose file in front of the addon");
    api.callMain<void>(slot::RemoveSearchPath, gmaPath.c_str(), "GMA");
    expect(!api.exists("lua/autorun/test.lua", "GMA"), "unmounting an addon");
    api.addSearchPath(gmaPath, "GAME", AddType::ToHead);
    expectText(api.readAll("a.txt", "GAME"), "from the addon", "an addon added to the head wins over loose files");
    expectText(api.readAll("sub/deep.txt", "GAME"), "from the addon", "also in a directory that exists loose");
    // The stock path query asks its addon layer only after the first loose path lacks the file: the custom font loader passes
    // the answer to AddFontResourceEx, which needs a file on disk.
    std::string looseA = api.fullPath("a.txt", "GAME");
    expect(looseA.size() > 6 && looseA.compare(looseA.size() - 6, 6, "\\a.txt") == 0 && looseA.find(".gma") == std::string::npos,
           "the full path of a file an addon shadows is the loose copy's: " + looseA);
    expectText(api.fullPath("lua/autorun/test.lua", "GAME"), gmaPath + "\\lua\\autorun\\test.lua", "a file only the addon holds keeps the addon's path");
    api.callMain<bool>(slot::RemoveSearchPath, gmaPath.c_str(), "GAME");
    expectText(api.readAll("a.txt", "GAME"), "hello\nworld\n", "the loose file again once it is removed");

    // A table longer than the first window parsed is read in a larger one.
    std::vector<fixtures::GmaFile> many;
    for (int i = 0; i < 3000; ++i) many.push_back({"materials/generated/" + std::string(60, 'd') + "/file" + std::to_string(i) + ".vmt", std::to_string(i)});
    const std::string manyPath = tree.root + "\\many.gma";
    writeFile(manyPath, fixtures::buildGma(many));
    api.addSearchPath(manyPath, "GMA");
    expectText(api.readAll(("materials/generated/" + std::string(60, 'd') + "/file2999.vmt").c_str(), "GMA"), "2999", "a table of 3000 files, longer than the first window");
    expectText(api.readAll(("materials/generated/" + std::string(60, 'd') + "/file0.vmt").c_str(), "GMA"), "0", "its first file");
    api.callMain<void>(slot::RemoveSearchPaths, "GMA");

    // Version 1 has no required content.
    fixtures::GmaOptions versionOne;
    versionOne.version = 1;
    expect(mountsAndServes(api, tree, "v1.gma", fixtures::buildGma({{"f.txt", "x"}}, versionOne), "f.txt"), "a version 1 addon mounts");

    // Addons are untrusted: nothing of a malformed one may be served.
    const std::string good = fixtures::buildGma({{"f.txt", "abc"}});
    const std::string header = fixtures::buildGmaHeader(fixtures::GmaOptions());
    const auto entry = [](uint64_t size, const std::string& name) {
        std::string record;
        fixtures::appendLittleEndian(record, 1, 4);
        record += name + '\0';
        fixtures::appendLittleEndian(record, size, 8);
        fixtures::appendLittleEndian(record, 0, 4);
        return record;
    };
    std::string badMagic = good;
    badMagic[0] = 'X';
    fixtures::GmaOptions unterminated;
    unterminated.terminateTable = false;
    fixtures::GmaOptions unendedRequired;
    const std::string unendedHeader = header.substr(0, 5 + 16) + "hl2";   // a required content list the file ends in
    const struct {
        const char* what;
        std::string bytes;
    } cases[] = {
        {"an empty file", ""},
        {"a file too small to hold a header", good.substr(0, 20)},
        {"a wrong magic", badMagic},
        {"a required content list that never ends", unendedHeader + std::string(40, 'x')},
        {"a table cut in the middle of a name", (header + entry(3, "f.txt")).substr(0, header.size() + 9)},
        {"a table cut after a name", (header + entry(3, "f.txt")).substr(0, header.size() + 12)},
        {"a table without its terminator", fixtures::buildGma({{"f.txt", "abc"}}, unterminated).substr(0, header.size() + entry(3, "f.txt").size())},
        {"data cut short", good.substr(0, good.size() - 6)},
        {"a file larger than the pack", header + entry(1000, "f.txt") + std::string(4, '\0') + "abc"},
        {"a file size above 2 GB", header + entry(2000000001ull, "f.txt") + std::string(4, '\0') + "abc"},
        {"a file size that wraps around", header + entry(UINT64_MAX, "f.txt") + std::string(4, '\0') + "abc"},
        {"a file name of 300 characters", header + entry(3, std::string(300, 'n')) + std::string(4, '\0') + "abc"},
        {"an empty file name", header + entry(3, "") + std::string(4, '\0') + "abc"},
    };
    int index = 0;
    for (const auto& malformed : cases)
        expect(!mountsAndServes(api, tree, "bad" + std::to_string(index++) + ".gma", malformed.bytes, "f.txt"), std::string("an addon with ") + malformed.what + " is not mounted");
    expect(mountsAndServes(api, tree, "good.gma", good, "f.txt"), "the same addon, well formed, mounts");
    expect(!api.exists("f.txt", "BADPACK"), "and leaves nothing behind once removed");
}

// A map in a workshop addon is no file on disk: it is copied out to MOD's cache/map_pack.bsp and the copy is mounted, as in
// the stock DLL.
void testMapInAddon(const Api& api, const Tree& tree) {
    section("map pack of a map inside an addon");
    const std::string bsp = fixtures::buildBsp(fixtures::buildZip({{"materials/fromaddon/x.vmt", "packed in the map", fixtures::ZipMethod::Stored}}));
    const std::string gmaPath = tree.root + "\\mapaddon.gma";
    writeFile(gmaPath, fixtures::buildGma({{"maps/g64_addon_map.bsp", bsp}}));
    api.addSearchPath(gmaPath, "GAME");
    api.addSearchPath(tree.writeDir, "MOD");
    api.addSearchPath("maps/g64_addon_map.bsp", "GAME", AddType::ToHead);
    expectText(api.readAll("materials/fromaddon/x.vmt", "GAME"), "packed in the map", "a file packed in a map that is inside an addon");
    const fs::path copy = fs::path(tree.writeDir) / "cache" / "map_pack.bsp";
    expect(fs::exists(copy) && fs::file_size(copy) == bsp.size(), "the map was copied to cache/map_pack.bsp under MOD");
    api.addSearchPath("maps/g64_no_such_map.bsp", "GAME", AddType::ToHead);
    expect(!api.exists("materials/fromaddon/x.vmt", "GAME"), "a map that cannot be found drops the previous map pack");
    api.callMain<bool>(slot::RemoveSearchPath, gmaPath.c_str(), "GAME");
    api.callMain<bool>(slot::RemoveSearchPath, tree.writeDir.c_str(), "MOD");
    closeCachedFolders();
    fs::remove_all(fs::path(tree.writeDir) / "cache");
}

void testMapPack(const Api& api, const Tree& tree) {
    section("map pack in a BSP");
    const std::vector<fixtures::ZipEntry> entries = mapZipEntries();
    const std::string zip = fixtures::buildZip(entries);
    api.addSearchPath(tree.mapA, "GAME");
    expectText(api.readAll("materials/maps/test/a.vmt", "GAME"), entries[0].content, "a stored entry");
    expectText(api.readAll("models/test/big.mdl", "GAME"), entries[1].content, "an LZMA entry of a zip");
    expectText(api.readAll("sound/test/small.wav", "GAME"), entries[2].content, "a small LZMA entry");
    expectText(api.readAll("maps/test.nav", "GAME"), entries[3].content, "a name stored with a backslash and capitals");
    expect(api.exists("particles/empty.pcf", "GAME") && api.sizeOf("particles/empty.pcf", "GAME") == 0, "an empty entry");
    expectText(api.readAll("models/test/big.mdl", "BSP"), entries[1].content, "the ID BSP names the map pack");
    // The unpacked bytes of a compressed entry are kept and shared by every open, while threads of the pack unpack ahead.
    std::atomic<int> wrongReads{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 6; ++i)
        readers.emplace_back([&, i] {
            const size_t entry = i % 2 == 0 ? 1 : 2;
            const char* const name = entry == 1 ? "models/test/big.mdl" : "sound/test/small.wav";
            for (int round = 0; round < 20; ++round)
                if (api.readAll(name, "GAME") != entries[entry].content) ++wrongReads;
        });
    for (std::thread& reader : readers) reader.join();
    expectEqual(wrongReads.load(), 0, "a compressed entry read on several threads at once");
    expect(api.exists("a.txt", "GAME") && !api.exists("a.txt", "BSP"), "and no other GAME path");
    expectEqual(api.sizeOf("models/test/big.mdl", "GAME"), 150000u, "Size of a compressed entry is its uncompressed size");
    expect(!api.exists("models", "GAME") || api.isDirectory("models", "GAME"), "a directory entry is not a file");
    expect(!api.isDirectory("models/test", "GAME") && !api.isDirectory("materials/maps", "GAME"), "IsDirectory does not see the directories of a map pack, as in the stock DLL");
    const std::vector<std::string> models = api.list("models/*", "GAME");
    std::string listed;
    for (const std::string& name : models) listed += name + ";";
    expect(listed.find("test/;") != std::string::npos, "listing a map pack directory: " + listed);
    expectText(api.readAll("materials/maps/test/a.vmt", "GAME", "rt"), entries[0].content, "text mode reads a map pack file as it is, as the stock DLL does");

    void* file = api.open("models/test/big.mdl", "rb", "GAME");
    char buffer[64];
    api.seek(file, 1000, SeekOrigin::Head);
    expectEqual(api.read(buffer, 40, file), 40, "a read in the middle of an LZMA entry");
    expectText(std::string(buffer, 40), entries[1].content.substr(1000, 40), "its bytes");
    api.seek(file, 149990, SeekOrigin::Head);
    expectEqual(api.read(buffer, 64, file), 10, "a read at its end");
    expect(api.atEnd(file) && api.sizeOfHandle(file) == 150000u, "EndOfFile and the size of the open entry");
    api.close(file);
    expectText(asyncReadAll(api, "models/test/big.mdl", "GAME"), entries[1].content, "an asynchronous read of an LZMA entry");
    expectText(asyncReadAll(api, "materials/maps/test/a.vmt", "GAME"), entries[0].content, "an asynchronous read of a stored entry");

    unsigned type = 99;
    api.fullPath("maps/test.nav", "GAME", &type);
    expectEqual(type, static_cast<unsigned>(kPathMapPackFile), "a map pack file is PATH_IS_MAPPACKFILE, as the stock DLL reports it");
    expectText(api.fullPath("maps/test.nav", "GAME", nullptr, kFilterCullPack), "<null>", "FILTER_CULLPACK skips the map pack");
    expect(api.fullPath("maps/test.nav", "GAME", nullptr, kFilterCullNonPack) != "<null>", "FILTER_CULLNONPACK keeps it");
    expectText(api.fullPath("a.txt", "GAME", nullptr, kFilterCullNonPack), "<null>", "and skips loose paths");

    // One map at a time: the pack of the next map replaces this one.
    api.addSearchPath(tree.mapB, "GAME");
    expect(api.exists("materials/only/b.vmt", "GAME") && !api.exists("maps/test.nav", "GAME"), "mounting a second map removes the pack of the first");
    api.addSearchPath(tree.mapB, "GAME");
    expect(api.exists("materials/only/b.vmt", "GAME"), "mounting it twice changes nothing");
    expect(api.callMain<bool>(slot::RemoveSearchPath, tree.mapB.c_str(), "GAME") && !api.exists("materials/only/b.vmt", "GAME"), "unmounting a map");
    writeFile(tree.loose + "\\materials\\only\\b.vmt", "loose");
    api.addSearchPath(tree.mapB, "GAME", AddType::ToHead);
    expectText(api.readAll("materials/only/b.vmt", "GAME"), "loose", "a loose file comes before a map added at the head, as in the stock DLL");
    api.callMain<bool>(slot::RemoveSearchPath, tree.mapB.c_str(), "GAME");
    closeCachedFolders();
    fs::remove_all(tree.loose + "\\materials\\only");

    // Maps the stock DLL mounts nothing for, and the other lump layout.
    fixtures::BspOptions oldVersion;
    oldVersion.version = 17;
    expect(!mountsAndServes(api, tree, "maps\\v17.bsp", fixtures::buildBsp(zip, oldVersion), "maps/test.nav"), "a BSP version below 19 has no pack mounted");
    oldVersion.version = 22;
    expect(!mountsAndServes(api, tree, "maps\\v22.bsp", fixtures::buildBsp(zip, oldVersion), "maps/test.nav"), "nor one above 21");
    fixtures::BspOptions l4d2;
    l4d2.l4d2Layout = true;
    expect(mountsAndServes(api, tree, "maps\\l4d2.bsp", fixtures::buildBsp(zip, l4d2), "maps/test.nav"), "the L4D2 lump layout is detected");
    fixtures::BspOptions newest;
    newest.version = 21;
    expect(mountsAndServes(api, tree, "maps\\v21.bsp", fixtures::buildBsp(zip, newest), "maps/test.nav"), "version 21 mounts");
    expect(!mountsAndServes(api, tree, "maps\\tiny.bsp", fixtures::buildBsp(std::string(16, 'z')), "maps/test.nav"), "a pak lump of 16 bytes is too short to be a zip");

    // Maps are untrusted: a broken zip is refused as a whole, and a broken entry fails when it is opened.
    std::string badMagic = fixtures::buildBsp(zip);
    badMagic[0] = 'X';
    std::string pakPastEnd = fixtures::buildBsp(zip);
    pakPastEnd.resize(pakPastEnd.size() - 40);
    // Fields of the end record (22 bytes at the end of the zip) and of the first central record are patched in place.
    const auto patched = [](std::string bytes, size_t position, char value) {
        bytes[position] = value;
        return bytes;
    };
    const auto firstCentralRecord = [](const std::string& bytes) { return bytes.find(std::string("PK\x01\x02", 4)); };
    const size_t endRecord = zip.size() - 22;
    const std::string noEnd = patched(zip, endRecord, 'X');
    const std::string twoDisks = patched(zip, endRecord + 4, 1);
    const std::string directoryOutside = patched(zip, endRecord + 15, static_cast<char>(0xFF));   // top byte of the central directory size
    const std::string badDirectoryRecord = patched(zip, firstCentralRecord(zip), 'X');
    const std::string singleStored = fixtures::buildZip({{"f.txt", "abc", fixtures::ZipMethod::Stored}});
    const std::string deflated = patched(singleStored, firstCentralRecord(singleStored) + 10, 8);   // compression method 8
    const struct {
        const char* what;
        std::string bytes;
    } cases[] = {
        {"a wrong magic", badMagic},
        {"a pak lump that reaches past the file", pakPastEnd},
        {"no end record", fixtures::buildBsp(noEnd)},
        {"a second disk", fixtures::buildBsp(twoDisks)},
        {"a central directory that leaves the zip", fixtures::buildBsp(directoryOutside)},
        {"a damaged central record", fixtures::buildBsp(badDirectoryRecord)},
        {"a method that is neither stored nor LZMA", fixtures::buildBsp(deflated)},
    };
    int index = 0;
    for (const auto& malformed : cases)
        expect(!mountsAndServes(api, tree, "maps\\bad" + std::to_string(index++) + ".bsp", malformed.bytes, "f.txt") && !api.exists("maps/test.nav", "BADPACK"),
               std::string("a map with ") + malformed.what + " is not mounted");

    // An entry whose local header or data is damaged mounts with the rest of the zip but fails to open.
    const std::string brokenLocal = patched(zip, 0, 'X');   // the local header of the first entry
    const std::string brokenPath = tree.root + "\\maps\\broken.bsp";
    writeFile(brokenPath, fixtures::buildBsp(brokenLocal));
    api.addSearchPath(brokenPath, "GAME");
    expect(api.open("materials/maps/test/a.vmt", "rb", "GAME") == nullptr, "an entry with a damaged local header does not open");
    expectText(api.readAll("maps/test.nav", "GAME"), entries[3].content, "while the other entries do");
    const std::vector<fixtures::ZipEntry> cutStream = {{"models/cut.mdl", compressibleBytes(5000, 3), fixtures::ZipMethod::LzmaZip}};
    std::string corrupt = fixtures::buildZip(cutStream);
    for (size_t i = 60; i < 120 && i < corrupt.size(); ++i) corrupt[i] = static_cast<char>(corrupt[i] ^ 0x5A);
    writeFile(brokenPath, fixtures::buildBsp(corrupt));
    api.callMain<bool>(slot::RemoveSearchPath, brokenPath.c_str(), "GAME");
    api.addSearchPath(brokenPath, "GAME");
    const std::string corruptRead = api.readAll("models/cut.mdl", "GAME");
    expect(corruptRead != cutStream[0].content, "corrupt LZMA data never reads back as the original");
    api.callMain<bool>(slot::RemoveSearchPath, brokenPath.c_str(), "GAME");

    // A claim of a huge uncompressed size must not allocate it.
    const std::string lzmaZip = fixtures::buildZip({{"models/big.mdl", "abc", fixtures::ZipMethod::LzmaZip}, {"maps/next.nav", "n", fixtures::ZipMethod::Stored}});
    const std::string hugeClaim = patched(lzmaZip, firstCentralRecord(lzmaZip) + 24 + 3, 0x7F);   // top byte of the uncompressed size
    expect(!mountsAndServes(api, tree, "maps\\huge.bsp", fixtures::buildBsp(hugeClaim), "models/big.mdl"), "an entry that claims over 256 MiB is refused");
    expect(mountsAndServes(api, tree, "maps\\huge.bsp", fixtures::buildBsp(hugeClaim), "maps/next.nav"), "and only that entry, as stock skips an entry of funny length");
    expect(mountsAndServes(api, tree, "maps\\fine.bsp", fixtures::buildBsp(zip), "maps/test.nav"), "the same map, well formed, mounts");

    // Only the files on the stock map pack whitelist (filesystem_stdio 0x17930) are mounted; the rest are left out with a warning.
    const struct {
        const char* name;
        bool allowed;
    } whitelistCases[] = {
        {"custom/particles_manifest.txt", false},
        {"particles/particles_manifest.txt", false},
        {"lua/autorun/client/x.lua", false},
        {"resource/fonts/x.ttf", false},
        {"materials/x/y.png", false},
        {"maps/a:b.txt", false},
        {"models/", false},
        {"sub/lighting.vhv", false},
        {"particles/fire.pcf", true},
        {"Materials\\Upper\\Case.VMT", true},
        {"maps/graphs/a.ain", true},
        {"maps/deep/x.txt", true},
        {"scripts/soundscapes_city.txt", true},
        {"resource/overviews/city.txt", true},
        {"data_static/a/b.json", true},
        {"shaders/fxc/x.vcs", true},
        {"lighting.vhv", true},
        {"props.ppl", true},
    };
    std::vector<fixtures::ZipEntry> whitelistEntries;
    for (const auto& entry : whitelistCases) whitelistEntries.push_back({entry.name, "x", fixtures::ZipMethod::Stored});
    const std::string whitelistPath = tree.root + "\\maps\\whitelist.bsp";
    writeFile(whitelistPath, fixtures::buildBsp(fixtures::buildZip(whitelistEntries)));
    api.addSearchPath(whitelistPath, "WHITELIST");
    for (const auto& entry : whitelistCases) {
        std::string probe = entry.name;
        std::replace(probe.begin(), probe.end(), '\\', '/');
        expect(api.exists(probe.c_str(), "WHITELIST") == entry.allowed, std::string(entry.name) + (entry.allowed ? " is mounted" : " is left out"));
    }
    api.callMain<void>(slot::RemoveSearchPaths, "WHITELIST");
}

// The slots that are small: the current directory, immediate availability, the generation counter, AddVPKFile, and the
// GMod subsystem objects, whose slots fail without crashing.
void testSmallSlots(const Api& api, const Tree& tree) {
    printf("small slots and subsystem objects\n");
    char directory[MAX_PATH];
    expect(api.callMain<bool>(slot::CurrentDirectory, directory, static_cast<int>(sizeof directory)) && directory[0] != '\0', "GetCurrentDirectory");
    char tiny[2];
    expect(!api.callMain<bool>(slot::CurrentDirectory, tiny, static_cast<int>(sizeof tiny)), "GetCurrentDirectory with a buffer that is too small");

    api.addSearchPath(tree.loose, "SMALL");
    expect(api.callMain<bool>(slot::IsFileImmediatelyAvailable, "a.txt", "SMALL"), "a loose file is immediately available");
    expect(api.callMain<bool>(slot::IsFileImmediatelyAvailable, "missing.txt", "SMALL"), "the stock slot answers true for every name");

    const int before = api.callMain<int>(slot::GenerationCounterGet);
    expectEqual(api.callMain<int>(slot::GenerationCounterIncrement), before + 1, "the generation counter increments");
    expectEqual(api.callMain<int>(slot::GenerationCounterGet), before + 1, "the generation counter reads back");

    api.callMain<void>(slot::AddVPKFile, tree.pack.c_str(), "SMALL", 1);
    expect(api.exists("models/a.mdl", "SMALL"), "AddVPKFile mounts a pack");

    for (int subsystem : {slot::GetAddonSystem, slot::GetGamemodeSystem, slot::GetGameDepotSystem, slot::GetLegacyAddons, slot::GetLanguage}) {
        void** object = api.callMain<void**>(subsystem);
        expect(object != nullptr && *object != nullptr, "a subsystem object with a table");
    }
    api.callMain<void>(slot::RemoveSearchPaths, "SMALL");
}
// ---------------------------------------------------------------------------------------------
// 2. The shape of the object.

void testInterface(Module& module) {
    section("interface shape");
    const auto create = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(module.handle, "CreateInterface"));
    int code = -1;
    void* main = create("VFileSystem022", &code);
    expect(main && code == 0, "VFileSystem022 is served with IFACE_OK");
    expect(create("vfilesystem022", &code) == main, "the name is matched without case");
    void* base = create("VBaseFileSystem011", &code);
    expect(base == static_cast<char*>(main) + 8, "VBaseFileSystem011 is the object plus 8");
    expect(create("NoSuchInterface001", &code) == nullptr && code == 1, "an unknown name gives null and IFACE_FAILED");
    expect(conform::vcall<void*>(main, conform::M_QueryInterface, "VBaseFileSystem011") == base, "QueryInterface");
    expect(!conform::vcall<bool>(main, conform::M_IsSteam), "IsSteam");

    void** mainTable = *static_cast<void***>(main);
    void** baseTable = *static_cast<void***>(base);
    int nullSlots = 0;
    for (int i = 0; i < kMainSlotCount; ++i) nullSlots += mainTable[i] == nullptr;
    for (int i = 0; i < kBaseSlotCount; ++i) nullSlots += baseTable[i] == nullptr;
    expectEqual(nullSlots, 0, "all 144 + 17 slots are filled");

    // An unimplemented slot returns its failure value whatever the arguments; the stock count of slots keeps
    // callers that use higher slots from reading past the table.
    expectEqual(conform::vcall<int64_t>(main, 14, "x", "y"), int64_t{0}, "AddPackFile (14) fails with 0");
    expectEqual(conform::vcall<int64_t>(main, 87), int64_t{0}, "BeginMapAccess (87) fails with 0");
    expectEqual(conform::vcall<int64_t>(base, 16, "a", "b", "c"), int64_t{0}, "UnzipFile (base 16) fails with 0");
}

// ---------------------------------------------------------------------------------------------
// 3. Conformance against the stock DLL.

// The calls of the scenario go through `api`, which is the recording proxy when the stock DLL is the target.
void runScenario(const Api& api, const Tree& tree) {
    api.addSearchPath(tree.loose, "GAME");
    api.addSearchPath(tree.second, "GAME");
    api.addSearchPath(tree.loose + "\\sub", "MOD");
    api.addSearchPath(tree.writeDir, "WRITE");
    api.addSearchPath(tree.pack, "GAME");

    for (const char* name : {"a.txt", "A.TXT", "only2.txt", "missing.txt", "sub\\deep.txt", "sub/deep.txt", "Mixed/casefile.txt",
                             "models/a.mdl", "models\\sub\\b.vtx", "MODELS/A.MDL", "readme", "", "sub", "./a.txt", "sub//deep.txt"}) {
        api.exists(name, "GAME");
        api.sizeOf(name, "GAME");
    }
    api.exists("a.txt", nullptr);
    api.exists("deep.txt", "MOD");
    api.exists("a.txt", "MOD");
    api.exists("a.txt", "NOPE");
    api.sizeOf("models/a.mdl", "GAME");
    api.exists((tree.loose + "\\a.txt").c_str(), "GAME");
    api.exists("../Second/only2.txt", "GAME");

    // Binary files are read in "rb" only: the CRT's text mode ends them at their first Ctrl-Z and its Tell does not
    // follow. Seeks to the end or past it are done on loose files only: the stock DLL lands one byte short of the end
    // of a pack entry (see docs/fs-rewrite.md).
    struct Subject {
        const char* name;
        bool text;
        bool loose;
    };
    for (const Subject& subject : {Subject{"a.txt", true, true}, Subject{"crlf.txt", true, true}, Subject{"bin.dat", false, true},
                                   Subject{"models/a.mdl", false, false}, Subject{"materials/x.vmt", true, false}, Subject{"readme", true, false},
                                   Subject{"empty.txt", true, true}, Subject{"big/blob.bin", false, false}}) {
        for (const char* mode : {"rb", "rt", "r"}) {
            if (!subject.text && mode[1] != 'b') continue;
            void* file = api.open(subject.name, mode, "GAME");
            if (!file) continue;
            char buffer[300];
            api.sizeOfHandle(file);
            api.read(buffer, 7, file);
            api.tell(file);
            api.atEnd(file);
            api.read(buffer, 300, file);
            api.tell(file);
            api.atEnd(file);
            api.read(buffer, 5, file);
            api.seek(file, 3, SeekOrigin::Head);
            api.tell(file);
            api.seek(file, 2, SeekOrigin::Current);
            api.tell(file);
            if (subject.loose) {
                api.seek(file, 0, SeekOrigin::Tail);
                api.tell(file);
                api.callMain<int>(slot::ReadEx, static_cast<void*>(buffer), 300, 40, file);
            }
            api.seek(file, 0, SeekOrigin::Head);
            while (api.readLine(buffer, 16, file)) {}
            api.atEnd(file);
            if (subject.loose) {
                api.seek(file, 100000, SeekOrigin::Head);
                api.tell(file);
                api.atEnd(file);
                api.read(buffer, 10, file);
            }
            api.close(file);
        }
    }
    api.open("missing.txt", "rb", "GAME");
    api.open("../Second/only2.txt", "rb", "GAME");
    api.open("a.txt", "rb", "NOPE");
    api.open((tree.loose + "\\a.txt").c_str(), "rb", nullptr);

    for (const char* name : {"a.txt", "only2.txt", "models/a.mdl", "models\\sub\\b.vtx", "missing.txt", "sub/deep.txt", "readme", "Mixed/casefile.txt", "sub", "models"}) {
        unsigned type = 77;
        for (int filter : {kFilterNone, kFilterCullPack, kFilterCullNonPack}) {
            api.fullPath(name, "GAME", &type, filter);
            api.fullPath(name, "GAME", nullptr, filter);
        }
        api.fullPath(name, nullptr, &type);
        char local[512];
        api.callMain<const char*>(slot::GetLocalPath, name, local, static_cast<int>(sizeof local));
    }
    char small[8];
    api.callMain<const char*>(slot::RelativePathToFullPath, "a.txt", "GAME", small, static_cast<int>(sizeof small), 0, static_cast<unsigned*>(nullptr));

    for (const std::string& full : {tree.loose + "\\a.txt", tree.second + "\\only2.txt", tree.loose + "\\sub\\deep.txt", tree.loose + "\\Mixed\\CaseFile.TXT",
                                    tree.pack + "\\models\\a.mdl", tree.root + "\\elsewhere.txt", std::string("a.txt"), tree.loose + "\\", tree.loose}) {
        char relative[512];
        api.callMain<bool>(slot::FullPathToRelativePath, full.c_str(), relative, static_cast<int>(sizeof relative));
        api.callMain<bool>(slot::FullPathToRelativePathEx, full.c_str(), "GAME", relative, static_cast<int>(sizeof relative));
        api.callMain<bool>(slot::FullPathToRelativePathEx, full.c_str(), "MOD", relative, static_cast<int>(sizeof relative));
    }

    for (const char* name : {"sub", "sub/", "models", "models/sub", "a.txt", "nodir", "Mixed", "mixed", ""}) api.isDirectory(name, "GAME");
    api.isDirectory("sub", "MOD");

    for (const char* wildcard : {"*", "*.txt", "sub/*", "sub/*.cfg", "*.nothing", "a.t?t", "models/*", "models/*.mdl", "*.*", "mixed/*", "big/*", "models/*l", "models/*b*.mdl", "models/a.*",
                                 "models/*.m", "models/?.mdl", "models/*.", "sub/", "models/"}) {
        for (const char* pathId : {"GAME", static_cast<const char*>(nullptr), "MOD"}) {
            FindHandle handle = kInvalidFindHandle;
            const char* name = api.callMain<const char*>(slot::FindFirstEx, wildcard, pathId, &handle);
            while (name) {
                api.callMain<bool>(slot::FindIsDirectory, handle);
                name = api.callMain<const char*>(slot::FindNext, handle);
            }
            if (handle != kInvalidFindHandle) {
                api.callMain<const char*>(slot::FindNext, handle);
                api.callMain<void>(slot::FindClose, handle);
            }
        }
    }

    void* out = api.open("conform_out.bin", "wb", "WRITE");
    if (out) {
        api.write("abc\ndef\n", 8, out);
        api.tell(out);
        api.close(out);
    }
    api.sizeOf("conform_out.bin", "WRITE");
    api.exists("conform_out.bin", "WRITE");
    out = api.open("conform_out.bin", "ab", "WRITE");
    if (out) {
        api.write("tail", 4, out);
        api.close(out);
    }
    api.sizeOf("conform_out.bin", "WRITE");
    out = api.open("conform_text.txt", "wt", "WRITE");
    if (out) {
        api.write("x\ny\n", 4, out);
        api.close(out);
    }
    api.sizeOf("conform_text.txt", "WRITE");

    // CUtlBuffer calls: growable and fixed buffers, a text buffer, a missing file, and files written from buffers.
    for (const char* name : {"bin.dat", "crlf.txt", "a.txt", "empty.txt", "missing.txt", "models/a.mdl"}) {
        conform::UtlBufHost growing(0, {}, true);
        api.callBase<bool>(baseslot::ReadFile, name, "GAME", static_cast<conform::UtlBuf*>(&growing), 0, 0, AllocFunc{});
        conform::UtlBufHost text(conform::UtlBuf::kText, std::string(5, 'x'), true);
        text.put = 5;
        api.callBase<bool>(baseslot::ReadFile, name, "GAME", static_cast<conform::UtlBuf*>(&text), 10, 3, AllocFunc{});
        conform::UtlBufHost fixed(0, std::string(8192, '\0'), false);
        api.callBase<bool>(baseslot::ReadFile, name, "GAME", static_cast<conform::UtlBuf*>(&fixed), 0, 0, AllocFunc{});
    }
    conform::UtlBufHost binaryOut(0, std::string_view("abc\0def\xff", 7), false);
    binaryOut.put = binaryOut.alloc;
    api.callBase<bool>(baseslot::WriteFile, "conform_buffer.bin", "WRITE", static_cast<conform::UtlBuf*>(&binaryOut));
    conform::UtlBufHost textOut(conform::UtlBuf::kText, "x\ny\n", false);
    textOut.put = textOut.alloc;
    api.callBase<bool>(baseslot::WriteFile, "conform_buffer.txt", "WRITE", static_cast<conform::UtlBuf*>(&textOut));
    conform::UtlBufHost readBack(0, {}, true);
    api.callBase<bool>(baseslot::ReadFile, "conform_buffer.bin", "WRITE", static_cast<conform::UtlBuf*>(&readBack), 0, 0, AllocFunc{});

    api.callMain<bool>(slot::RemoveSearchPath, tree.second.c_str(), "GAME");
    api.callMain<bool>(slot::RemoveSearchPath, tree.second.c_str(), "GAME");
    api.exists("only2.txt", "GAME");
    api.fullPath("a.txt", "GAME");
}

// Names the module and offset of a crash, so a fault inside a DLL under test is attributable.
LONG CALLBACK reportFault(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
    const void* address = info->ExceptionRecord->ExceptionAddress;
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(address), &module))
        GetModuleFileNameA(module, name, sizeof name);
    printf("  FAULT 0x%08lx at %p = %s + 0x%llx\n", code, address, name, static_cast<unsigned long long>(static_cast<const char*>(address) - reinterpret_cast<const char*>(module)));
    return EXCEPTION_CONTINUE_SEARCH;
}

using Scenario = void (*)(const Api&, const Tree&);

// Records `scenario` on the stock DLL and replays it on ours; the two must not differ on any call.
void recordAndReplay(const char* label, Scenario scenario, size_t minimumCalls, Module& stock, Module& ours, const Tree& tree, const std::string& scratchDirectory) {
    const std::string tracePath = scratchDirectory + "\\fstest.gtrace";
    {
        conform::Writer writer;
        if (!writer.openFile(tracePath.c_str())) {
            ++g_failures;
            printf("  FAIL: cannot write %s\n", tracePath.c_str());
            return;
        }
        const std::unique_ptr<conform::Proxy> proxy = conform::createProxy(stock.api->main(), stock.api->base(), &writer);
        scenario(Api(proxy->mainIface(), proxy->baseIface()), tree);
        writer.close();
        printf("  %s: recorded %llu calls on the stock DLL\n", label, static_cast<unsigned long long>(writer.count()));
    }

    // The scenario's own output files must not exist when the same scenario runs again on our DLL.
    for (const char* produced : {"conform_out.bin", "conform_text.txt", "conform_buffer.bin", "conform_buffer.txt"}) fs::remove(fs::path(tree.writeDir) / produced);

    conform::Trace trace;
    if (!trace.loadFile(tracePath.c_str())) {
        ++g_failures;
        printf("  FAIL: cannot read the trace: %s\n", trace.error.c_str());
        return;
    }
    conform::ReplayOpts options;
    options.maxDiffs = 40;
    const conform::ReplayResult result = conform::replay(trace, ours.api->main(), ours.api->base(), options);
    for (const std::string& line : result.lines) printf("  DIFF %s\n", line.c_str());
    printf("  records %zu, replayed %zu, not covered by the harness %zu, skipped %zu, differences %zu\n", result.records, result.replayed,
           result.skippedUncovered, result.skippedOther, result.diffs);
    expectEqual(result.diffs, size_t{0}, std::string(label) + ": no difference between the stock DLL and ours on the recorded calls");
    expect(result.replayed >= minimumCalls, std::string(label) + ": the scenario replayed a meaningful number of calls");
}

// The map pack calls: lookups, reads, listings and path conversions on a map mounted as a search path.
void runMapScenario(const Api& api, const Tree& tree) {
    api.addSearchPath(tree.loose, "MAPS");
    api.addSearchPath(tree.mapA, "MAPS");

    const char* const names[] = {"materials/maps/test/a.vmt", "models/test/big.mdl", "sound/test/small.wav", "maps/test.nav", "MAPS\\TEST.NAV", "particles/empty.pcf",
                                 "models", "models/test", "models/", "missing.txt", "a.txt", "materials/maps/test"};
    for (const char* name : names) {
        api.exists(name, "MAPS");
        api.sizeOf(name, "MAPS");
        api.isDirectory(name, "MAPS");
        unsigned type = 77;
        for (int filter : {kFilterNone, kFilterCullPack, kFilterCullNonPack}) {
            api.fullPath(name, "MAPS", &type, filter);
            api.fullPath(name, nullptr, nullptr, filter);
        }
        char local[512];
        api.callMain<const char*>(slot::GetLocalPath, name, local, static_cast<int>(sizeof local));
    }
    for (const char* name : {"materials/maps/test/a.vmt", "models/test/big.mdl", "sound/test/small.wav", "maps/test.nav", "particles/empty.pcf"}) {
        for (const char* mode : {"rb", "rt"}) {
            void* file = api.open(name, mode, "MAPS");
            if (!file) continue;
            char buffer[300];
            api.sizeOfHandle(file);
            api.read(buffer, 7, file);
            api.tell(file);
            api.atEnd(file);
            api.read(buffer, 300, file);
            api.tell(file);
            api.atEnd(file);
            api.seek(file, 3, SeekOrigin::Head);
            api.tell(file);
            api.read(buffer, 11, file);
            api.seek(file, 2, SeekOrigin::Current);
            api.tell(file);
            api.seek(file, 100000, SeekOrigin::Head);
            api.tell(file);
            api.atEnd(file);
            api.read(buffer, 10, file);
            api.seek(file, 0, SeekOrigin::Tail);
            api.tell(file);
            api.seek(file, 0, SeekOrigin::Head);
            while (api.readLine(buffer, 16, file)) {}
            api.atEnd(file);
            api.close(file);
        }
    }
    // The order of the subdirectories of a map pack root is the stock DLL's hash order, so the root is not listed.
    for (const char* wildcard : {"*.vmt", "models/*", "models/test/*", "materials/maps/test/*", "maps/*", "*.nav", "sound/*", "particles/*", "nothing/*", "materials/maps/*.*", "maps/*.*",
                                 "models/tes?", "models/test", "models/*t*", "models/test/"}) {
        for (const char* pathId : {"MAPS"}) {
            FindHandle handle = kInvalidFindHandle;
            const char* name = api.callMain<const char*>(slot::FindFirstEx, wildcard, pathId, &handle);
            while (name) {
                api.callMain<bool>(slot::FindIsDirectory, handle);
                name = api.callMain<const char*>(slot::FindNext, handle);
            }
            if (handle != kInvalidFindHandle) api.callMain<void>(slot::FindClose, handle);
        }
    }
    for (const std::string& full : {tree.mapA + "\\maps\\test.nav", tree.mapA, tree.mapA + "\\", tree.loose + "\\a.txt"}) {
        char relative[512];
        api.callMain<bool>(slot::FullPathToRelativePath, full.c_str(), relative, static_cast<int>(sizeof relative));
        api.callMain<bool>(slot::FullPathToRelativePathEx, full.c_str(), "MAPS", relative, static_cast<int>(sizeof relative));
    }

    // The second map replaces the first; the same map twice changes nothing.
    api.addSearchPath(tree.mapB, "MAPS");
    api.addSearchPath(tree.mapB, "MAPS");
    for (const char* name : {"materials/only/b.vmt", "maps/test.nav", "a.txt"}) {
        api.exists(name, "MAPS");
        api.fullPath(name, "MAPS");
    }
    api.callMain<bool>(slot::RemoveSearchPath, tree.mapB.c_str(), "MAPS");
    api.exists("materials/only/b.vmt", "MAPS");
    api.addSearchPath(tree.mapA, "MAPS", AddType::ToHead);
    api.exists("maps/test.nav", "MAPS");
    api.fullPath("a.txt", "MAPS");
    api.addSearchPath(tree.mapOld, "MAPS");
    api.exists("maps/test.nav", "MAPS");
    api.addSearchPath(tree.mapL4d2, "MAPS");
    api.exists("maps/test.nav", "MAPS");
    api.fullPath("maps/test.nav", "MAPS");
    api.callMain<void>(slot::RemoveSearchPaths, "MAPS");
}
// Records the scenario on the stock DLL, replays it on ours.
void compareWithStock(const Api& stockApi, const Api& oursApi, const Tree& tree);
void compareBuildSearchPaths(const Api& stockApi, const Api& oursApi, const std::string& binDirectory);
void compareNameForms(const Api& stockApi, const Api& oursApi, const Tree& tree);
#include "fstest_subsystems.inc"

void testConformance(Module& ours, const std::string& stockDirectory, const Tree& tree, const std::string& scratchDirectory) {
    section("conformance against the stock DLL");
    const std::string stockDll = stockDirectory + "\\filesystem_stdio.dll";
    if (!fs::exists(stockDll)) {
        leaveOut(Needs::Game, stockDll + " not found");
        return;
    }
    Module stock;
    if (!loadModule(stockDll, stockDirectory, stock)) {
        ++g_failures;
        printf("  FAIL: cannot load the stock DLL: %s\n", stock.error.c_str());
        return;
    }

    printf("  stock DLL loaded and initialised\n");
    if (std::getenv("FSTEST_ONLY_SUBSYSTEMS")) {   // the subsystem comparisons alone, for a quick run
        Api onlyStockApi(stock.api->main(), stock.api->base());
        Api onlyOursApi(ours.api->main(), ours.api->base());
        compareBuildSearchPaths(onlyStockApi, onlyOursApi, stockDirectory);
        compareSubsystems({stock, ours, onlyStockApi, onlyOursApi, fs::path(stockDirectory).parent_path().parent_path(), stockDirectory});
        return;
    }
    recordAndReplay("search paths, loose files and VPK", runScenario, 1000, stock, ours, tree, scratchDirectory);
    recordAndReplay("map pack", runMapScenario, 200, stock, ours, tree, scratchDirectory);
    // The stock DLL on the same tree, for the pieces the harness cannot carry.
    Api stockApi(stock.api->main(), stock.api->base());
    Api oursApi(ours.api->main(), ours.api->base());
    compareWithStock(stockApi, oursApi, tree);
    compareNameForms(stockApi, oursApi, tree);
    section("ReadFile / WriteFile compared with the stock DLL");
    for (const char* name : {"bin.dat", "crlf.txt", "a.txt", "empty.txt", "missing.txt", "models/a.mdl"}) {
        for (unsigned char flags : {static_cast<unsigned char>(0), static_cast<unsigned char>(UtlBuffer::kText),
                                    static_cast<unsigned char>(UtlBuffer::kText | UtlBuffer::kContainsCrlf)}) {
            for (const int limit : {0, 10}) {
                for (const int start : {0, 3}) {
                    for (const int initialPut : {0, 5}) {
                        TestBuffer fromStock(flags, 8192, initialPut), fromOurs(flags, 8192, initialPut);
                        const bool stockResult = readFileInto(stockApi, name, "GAME", fromStock.buffer, limit, start);
                        const bool oursResult = readFileInto(oursApi, name, "GAME", fromOurs.buffer, limit, start);
                        char what[160];
                        snprintf(what, sizeof what, "ReadFile %s flags %u limit %d start %d put %d", name, flags, limit, start, initialPut);
                        const bool same = stockResult == oursResult && fromStock.buffer.put == fromOurs.buffer.put && fromStock.contents() == fromOurs.contents()
                                          && fromStock.buffer.maxPut == fromOurs.buffer.maxPut && fromStock.buffer.error == fromOurs.buffer.error
                                          && std::equal(fromStock.external.begin(), fromStock.external.begin() + fromStock.buffer.put + 1, fromOurs.external.begin());
                        expect(same, what);
                        if (!same)
                            printf("    stock: result %d put %d maxPut %d error %d; ours: result %d put %d maxPut %d error %d\n", stockResult, fromStock.buffer.put,
                                   fromStock.buffer.maxPut, fromStock.buffer.error, oursResult, fromOurs.buffer.put, fromOurs.buffer.maxPut, fromOurs.buffer.error);
                    }
                }
            }
        }
    }
    for (unsigned char flags : {static_cast<unsigned char>(0), static_cast<unsigned char>(UtlBuffer::kText),
                                static_cast<unsigned char>(UtlBuffer::kText | UtlBuffer::kContainsCrlf)}) {
        for (const char* payload : {"plain", "a\nb\n", "", "x\r\ny"}) {
            TestBuffer buffer(flags, 64, static_cast<int>(std::strlen(payload)));
            std::memcpy(buffer.buffer.memory, payload, std::strlen(payload));
            const bool stockResult = stockApi.callBase<bool>(baseslot::WriteFile, "cmp_stock.bin", "WRITE", &buffer.buffer);
            const bool oursResult = oursApi.callBase<bool>(baseslot::WriteFile, "cmp_ours.bin", "WRITE", &buffer.buffer);
            const std::string stockFile = stockApi.readAll((tree.writeDir + "\\cmp_stock.bin").c_str(), nullptr);
            const std::string oursFile = oursApi.readAll((tree.writeDir + "\\cmp_ours.bin").c_str(), nullptr);
            char what[160];
            snprintf(what, sizeof what, "WriteFile flags %u payload \"%s\"", flags, payload);
            expect(stockResult == oursResult && stockFile == oursFile, what);
        }
    }
    compareBuildSearchPaths(stockApi, oursApi, stockDirectory);   // last: it replaces the search paths of both DLLs
    const fs::path installFolder = fs::path(stockDirectory).parent_path().parent_path();
    if (fs::exists(installFolder / "garrysmod" / "gameinfo.txt")) compareSubsystems({stock, ours, stockApi, oursApi, installFolder, stockDirectory});
}

// ---------------------------------------------------------------------------------------------
// Milestone 3: the remaining slots.

std::string readAllOf(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct FakeBacking : MemoryFileBacking {
    std::string name;
    std::string bytes;
    int finalReleases = 0;
};

void fakeDestroy(void*, unsigned) {}
bool fakeFinalRelease(void* self) {
    ++static_cast<FakeBacking*>(static_cast<MemoryFileBacking*>(self))->finalReleases;
    return false;
}
void* g_fakeVtable[] = {reinterpret_cast<void*>(&fakeDestroy), reinterpret_cast<void*>(&fakeFinalRelease)};

void makeFake(FakeBacking& fake, const char* name, const std::string& bytes, int length) {
    fake.vtable = g_fakeVtable;
    fake.references = 1;
    fake.fileSystem = nullptr;
    fake.registrations = 0;
    fake.name = name;
    fake.bytes = bytes;
    fake.fileName = fake.name.c_str();
    fake.data = fake.bytes.data();
    fake.length = length;
}

void testFileManagement(const Api& api, const Tree& tree) {
    section("file management: create, rename, remove, times, attributes");
    const std::string dir = tree.root + "\\m3";
    fs::create_directories(dir);
    api.addSearchPath(dir, "M3");

    api.callMain<void>(slot::CreateDirHierarchy, "one/two/three", "M3");
    expect(fs::is_directory(dir + "\\one\\two\\three"), "CreateDirHierarchy builds every level");
    expect(api.callMain<bool>(slot::IsDirectory, "one/two", "M3"), "and they are visible as directories");
    api.callMain<void>(slot::CreateDirHierarchy, "one/two/three", "M3");
    api.callMain<void>(slot::CreateDirHierarchy, "../escape", "M3");
    expect(!fs::exists(tree.root + "\\escape"), "a name that steps out of the write path creates nothing");
    api.callMain<void>(slot::CreateDirHierarchy, "//M3/viaid/x", nullptr);
    expect(fs::is_directory(dir + "\\viaid\\x"), "a //id/ prefix names the path ID");
    expect(api.callMain<bool>(slot::IsDirectory, "//M3/one/two", nullptr), "IsDirectory takes the prefix");
    expect(!api.callMain<bool>(slot::IsDirectory, "//NOSUCHID/one/two", "M3"), "and the prefix wins over the path ID passed");

    void* file = api.open("one/f.txt", "wb", "M3");
    expect(file != nullptr, "write a file");
    api.write("hello", 5, file);
    api.close(file);
    // The engine asks for its configuration files this way ("//MOD/cfg/config.cfg" with no path ID).
    expect(api.exists("//M3/one/f.txt", nullptr) && api.sizeOf("//M3/one/f.txt", nullptr) == 5, "FileExists and Size take the prefix");
    expect(api.exists("//*/one/f.txt", "M3") && !api.exists("//NOSUCHID/one/f.txt", "M3"), "\"*\" names no path ID, and the prefix wins over the one passed");
    expect(api.callMain<bool>(slot::RenameFile, "one/f.txt", "one/two/g.txt", "M3"), "RenameFile");
    expect(!fs::exists(dir + "\\one\\f.txt") && fs::exists(dir + "\\one\\two\\g.txt"), "the file moved");
    expect(api.callMain<bool>(slot::RenameFile, "one/two/g.txt", "fresh/deep/h.txt", "M3") && fs::exists(dir + "\\fresh\\deep\\h.txt"),
           "RenameFile creates the destination directory");
    expect(!api.callMain<bool>(slot::RenameFile, "nothing.txt", "x.txt", "M3"), "RenameFile of a missing file fails");

    expect(api.callMain<bool>(slot::RemoveFile, "fresh/deep/h.txt", "M3") && !fs::exists(dir + "\\fresh\\deep\\h.txt"), "RemoveFile removes a file");
    expect(!api.callMain<bool>(slot::RemoveFile, "fresh/deep/h.txt", "M3"), "and fails the second time");
    expect(api.callMain<bool>(slot::RemoveFile, "fresh/deep", "M3") && !fs::exists(dir + "\\fresh\\deep"), "RemoveFile removes an empty directory");
    expect(!api.callMain<bool>(slot::RemoveFile, "../m3escape", "M3"), "RemoveFile refuses a name that steps out");

    api.callMain<void>(slot::CreateDirHierarchy, "stamp", "M3");
    file = api.open("stamp/t.txt", "wb", "M3");
    api.write("x", 1, file);
    api.close(file);
    const long when = api.callBase<long>(baseslot::GetFileTime, "stamp/t.txt", "M3");
    expect(when > 1600000000 && std::abs(static_cast<long long>(when) - static_cast<long long>(time(nullptr))) < 3600, "GetFileTime is a recent unix time");
    expectEqual(api.callBase<long>(baseslot::GetFileTime, "stamp/none.txt", "M3"), 0L, "GetFileTime of a missing file is 0");
    char text[64];
    const char* formatted = api.callMain<const char*>(slot::FileTimeToString, text, static_cast<int>(sizeof text), 86400L * 365);
    expect(formatted == text && std::strlen(text) == 24, "FileTimeToString: ctime text without the line feed");

    expect(api.callBase<bool>(baseslot::IsFileWritable, "stamp/t.txt", "M3"), "a new file is writable");
    expect(api.callBase<bool>(baseslot::SetFileWritable, "stamp/t.txt", false, "M3") && !api.callBase<bool>(baseslot::IsFileWritable, "stamp/t.txt", "M3"), "SetFileWritable(false)");
    expect(api.callBase<bool>(baseslot::SetFileWritable, "stamp/t.txt", true, "M3") && api.callBase<bool>(baseslot::IsFileWritable, "stamp/t.txt", "M3"), "and back");
    expect(!api.callBase<bool>(baseslot::IsFileWritable, "stamp/none.txt", "M3"), "a missing file is not writable");
    expect(api.callBase<bool>(baseslot::Precache, "stamp/t.txt", "M3") && !api.callBase<bool>(baseslot::Precache, "stamp/none.txt", "M3"), "Precache");

    char list[512];
    const int length = api.callMain<int>(slot::GetSearchPath, "M3", false, list, static_cast<int>(sizeof list));
    expect(length == static_cast<int>(std::strlen(list)) + 1 && std::string(list) == lowerCase(dir) + "\\", "GetSearchPath lists the path of the ID, lower case with a trailing separator");
    expect(api.callMain<int>(slot::GetSearchPath, "NOSUCH", false, list, static_cast<int>(sizeof list)) == 1 && list[0] == '\0', "an empty string for an unknown ID");
    char tiny[4];
    api.callMain<int>(slot::GetSearchPath, "M3", false, tiny, static_cast<int>(sizeof tiny));
    expectEqual(std::string(tiny), lowerCase(dir).substr(0, 3), "GetSearchPath cuts to the buffer");

    section("FPrintf, file names, path fix-up, ReadFileEx, OpenEx");
    file = api.open("stamp/p.txt", "wb", "M3");
    expectEqual(api.callMain<int>(slot::FPrintf, file, "%s=%d;", "value", 42), 9, "FPrintf returns the byte count");
    api.close(file);
    expectText(readAllOf(dir + "\\stamp\\p.txt"), "value=42;", "FPrintf wrote the text");

    const auto findOrAdd = [&](const char* name) { return api.callMain<uint32_t>(slot::FindOrAddFileName, name); };
    const uint32_t first = findOrAdd("models/props/crate.mdl");
    expect(first != 0 && findOrAdd("MODELS\\props\\CRATE.mdl") == first, "FindOrAddFileName: same name, any case or slash, same handle");
    expect(findOrAdd("models/props/other.mdl") != first, "another file gets another handle");
    expectEqual(api.callMain<int>(slot::GetPathIndex, &first), static_cast<int>(first & 0xFFFF), "GetPathIndex is the directory part");
    expectEqual(api.callMain<uint32_t>(slot::FindFileName, "models/props/crate.mdl"), first, "FindFileName finds it");
    expectEqual(api.callMain<uint32_t>(slot::FindFileName, "never/added.mdl"), 0u, "and answers 0 for an unknown name");
    char name[128];
    const uint32_t zeroHandle = 0;
    expect(api.callMain<bool>(slot::String, &first, name, static_cast<int>(sizeof name)) && std::string(name) == "models\\props\\crate.mdl", "String gives the name back with backslashes");
    expect(!api.callMain<bool>(slot::String, &first, name, 5), "String refuses a buffer that is too small");
    expect(!api.callMain<bool>(slot::String, &zeroHandle, name, static_cast<int>(sizeof name)), "and handle 0");

    char fixed[128];
    expect(api.callMain<bool>(slot::FixUpPath, "Models/Props//Crate.MDL", fixed, static_cast<int>(sizeof fixed)) && std::string(fixed) == "models\\props\\crate.mdl", "FixUpPath: backslashes, one separator, lower case");
    expect(!api.callMain<bool>(slot::FixUpPath, "Models/Props//Crate.MDL", fixed, 8), "FixUpPath with a small buffer");

    api.addSearchPath(tree.loose, "SMALL");
    void* data = nullptr;
    int bytes = api.callMain<int>(slot::ReadFileEx, "a.txt", "SMALL", &data, true, false, 0, 0, nullptr);
    expect(bytes > 0 && data && static_cast<char*>(data)[bytes] == '\0' && api.sizeOf("a.txt", "SMALL") == static_cast<unsigned>(bytes), "ReadFileEx reads the file and terminates it");
    g64sdk::freeGameMemory(data);
    data = nullptr;
    bytes = api.callMain<int>(slot::ReadFileEx, "bin.dat", "SMALL", &data, false, true, 100, 10, nullptr);
    expect(bytes == 100 && data && std::memcmp(data, patternBytes(1000, 1).data() + 10, 100) == 0, "with a limit, a start and an optimal buffer");
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    data = nullptr;
    expectEqual(api.callMain<int>(slot::ReadFileEx, "missing.txt", "SMALL", &data, false, false, 0, 0, nullptr), 0, "ReadFileEx of a missing file");

    char* resolved = reinterpret_cast<char*>(1);
    void* handle = api.callMain<void*>(slot::OpenEx, "a.txt", "rb", 0u, "SMALL", &resolved);
    expect(handle != nullptr && resolved && fs::path(resolved).filename() == "a.txt" && fs::exists(resolved), "OpenEx reports the full path it opened");
    api.close(handle);
    g64sdk::freeGameMemory(resolved);
    resolved = reinterpret_cast<char*>(1);
    expect(api.callMain<void*>(slot::OpenEx, "missing.txt", "rb", 0u, "SMALL", &resolved) == nullptr && resolved == nullptr, "OpenEx of a missing file gives no name");

    unsigned a = 0, b = 0, c = 0;
    expect(!api.callMain<bool>(slot::GetOptimalIOConstraints, nullptr, &a, &b, &c) && a == 1 && b == 1 && c == 1, "GetOptimalIOConstraints: no constraint");
    float progress = 1.0f;
    bool complete = false;
    expect(api.callMain<bool>(slot::GetWaitForResourcesProgress, 0, &progress, &complete) && progress == 0.0f && complete, "GetWaitForResourcesProgress: complete");
    expectEqual(api.callMain<int>(slot::WaitForResources, "x"), 1, "WaitForResources");
    expectEqual(api.callMain<int>(slot::GetDVDMode), 0, "GetDVDMode");
    void* reload = reinterpret_cast<void*>(1);
    api.callMain<void>(slot::RegisterFileWhitelist, nullptr, &reload);
    expect(reload == nullptr, "RegisterFileWhitelist clears the reload list");
    api.callMain<void>(slot::SetWhitelistSpewFlags, 5);
    expectEqual(api.callMain<int>(slot::GetWhitelistSpewFlags), 5, "the whitelist spew flags read back");
    api.callMain<void>(slot::SetWarningLevel, 2);
    api.callMain<void>(slot::AddLoggingFunc, reinterpret_cast<void*>(0x10));
    api.callMain<void>(slot::RemoveLoggingFunc, reinterpret_cast<void*>(0x10));

    void* module = api.callMain<void*>(slot::LoadModule, "kernel32.dll", "NOSUCH", false);
    expect(module != nullptr, "LoadModule falls back to the bare name");
    api.callMain<void>(slot::UnloadModule, module);
    expect(api.callMain<void*>(slot::LoadModule, "no_such_module_here.dll", "M3", false) == nullptr, "LoadModule of a missing module");
    api.callMain<void>(slot::RemoveSearchPaths, "SMALL");
}

void testMemoryFiles(const Api& api, const Tree& tree) {
    section("memory files and file caches");
    FakeBacking one;
    makeFake(one, "scripts\\fake.txt", "in memory", 9);
    FakeBacking* existing = reinterpret_cast<FakeBacking*>(1);
    expect(api.callMain<bool>(slot::RegisterMemoryFile, &one, &existing) && existing == nullptr, "RegisterMemoryFile");
    expectEqual(one.registrations, 1, "one registration");
    void* file = api.open("scripts/fake.txt", "rb", nullptr);
    expect(file != nullptr && api.sizeOfHandle(file) == 9, "Open finds it by name, without a path ID");
    char buffer[16] = {};
    expectEqual(api.read(buffer, 9, file), 9, "reading it");
    expectEqual(std::string(buffer), std::string("in memory"), "gives the registered bytes");
    api.seek(file, 3, SeekOrigin::Head);
    expectEqual(api.read(buffer, 4, file), 4, "after a seek");
    api.close(file);
    expectEqual(one.references, 2L, "a closed file gives its reference back (the creator's and the registry's remain)");
    file = api.open("scripts/fake.txt", "rb", "GAME");
    expect(file != nullptr, "also under the GAME path ID");
    if (file) api.close(file);
    expect(api.open("scripts/fake.txt", "rb", "M3") == nullptr, "but not under another");

    FakeBacking two;
    makeFake(two, "scripts\\fake.txt", "other", 5);
    existing = nullptr;
    expect(!api.callMain<bool>(slot::RegisterMemoryFile, &two, &existing) && existing == &one, "a second backing with the same name reports the first");
    expectEqual(one.registrations, 2, "and counts as a registration of it");
    api.callMain<void>(slot::UnregisterMemoryFile, &one);
    api.callMain<void>(slot::UnregisterMemoryFile, &one);
    expect(api.open("scripts/fake.txt", "rb", nullptr) == nullptr, "after the last unregistration the name is gone");

    FakeBacking hidden;
    makeFake(hidden, "scripts\\hidden.txt", "", -1);
    existing = nullptr;
    api.callMain<bool>(slot::RegisterMemoryFile, &hidden, &existing);
    fs::create_directories(tree.loose + "\\scripts");
    writeFile(fs::path(tree.loose) / "scripts" / "hidden.txt", "on disk");
    api.addSearchPath(tree.loose, "GAME");
    expect(api.open("scripts/hidden.txt", "rb", nullptr) == nullptr, "a backing of length -1 hides the file on disk");
    api.callMain<void>(slot::UnregisterMemoryFile, &hidden);
    void* disk = api.open("scripts/hidden.txt", "rb", nullptr);
    expect(disk != nullptr, "and unregistering shows it again");
    if (disk) api.close(disk);

    void* cache = api.callMain<void*>(slot::CreateFileCache);
    expect(cache != nullptr, "CreateFileCache");
    const char* names[] = {"a.txt", "missing.txt", "models/a.mdl"};
    api.callMain<void>(slot::AddFilesToFileCache, cache, names, 3, "GAME");
    for (int wait = 0; wait < 5000 && !api.callMain<bool>(slot::IsFileCacheLoaded, cache); ++wait) Sleep(1);
    expect(api.callMain<bool>(slot::IsFileCacheLoaded, cache), "the file cache finishes loading");
    expect(api.callMain<bool>(slot::IsFileCacheFileLoaded, cache, "a.txt") && api.callMain<bool>(slot::IsFileCacheFileLoaded, cache, "models/a.mdl"), "its files are registered");
    file = api.open("models/a.mdl", "rb", nullptr);
    expect(file != nullptr && api.sizeOfHandle(file) == 5000, "Open serves a cached file");
    if (file) {
        std::string content(5000, '\0');
        api.read(content.data(), 5000, file);
        expect(content == tree.packModel, "with its bytes");
        api.close(file);
    }
    api.callMain<void>(slot::NotifyFileUnloaded, "a.txt", "GAME");
    api.callMain<void>(slot::DestroyFileCache, cache);
    expect(!api.callMain<bool>(slot::IsFileCacheFileLoaded, nullptr, "a.txt"), "destroying the cache unregisters its files");
    file = api.open("models/a.mdl", "rb", "GAME");
    expect(file != nullptr, "and the files are still found on the search paths");
    if (file) api.close(file);
    api.callMain<bool>(slot::RemoveSearchPath, tree.loose.c_str(), "GAME");
}

void testAsyncWrites(const Api& api, const Tree& tree) {
    section("async writes, flush, suspend, priority");
    const std::string dir = tree.root + "\\m3";
    void* control = nullptr;
    const char payload[] = "async payload";
    expectEqual(api.callMain<int>(slot::AsyncWrite, (dir + "\\aw.bin").c_str(), payload, 13, false, false, &control), kOk, "AsyncWrite");
    expect(control != nullptr, "returns a control");
    expectEqual(finishJob(api, control), kOk, "finishes");
    api.callMain<void>(slot::AsyncRelease, control);
    expectText(readAllOf(dir + "\\aw.bin"), "async payload", "the file has the bytes");

    control = nullptr;
    expectEqual(api.callMain<int>(slot::AsyncAppend, (dir + "\\aw.bin").c_str(), "++", 2, false, &control), kOk, "AsyncAppend");
    finishJob(api, control);
    api.callMain<void>(slot::AsyncRelease, control);
    expectText(readAllOf(dir + "\\aw.bin"), "async payload++", "appended");

    writeFile(fs::path(dir) / "src.txt", "[from]");
    control = nullptr;
    expectEqual(api.callMain<int>(slot::AsyncAppendFile, (dir + "\\aw.bin").c_str(), "src.txt", &control), kOk, "AsyncAppendFile");
    finishJob(api, control);
    api.callMain<void>(slot::AsyncRelease, control);
    expectText(readAllOf(dir + "\\aw.bin"), "async payload++[from]", "the other file's bytes were appended");

    TestBuffer buffer(0, 64, 4);
    std::memcpy(buffer.buffer.memory, "buff", 4);
    control = nullptr;
    expectEqual(api.callMain<int>(slot::AsyncWriteFile, (dir + "\\aw2.bin").c_str(), &buffer.buffer, 4, false, false, &control), kOk, "AsyncWriteFile");
    finishJob(api, control);
    api.callMain<void>(slot::AsyncRelease, control);
    expectText(readAllOf(dir + "\\aw2.bin"), "buff", "writes a buffer's bytes");

    expectEqual(api.callMain<int>(slot::AsyncWrite, nullptr, payload, 13, false, false, nullptr), static_cast<int>(AsyncStatus::Failure), "AsyncWrite without a name fails");

    api.addSearchPath(tree.loose, "ASYNCM3");
    control = nullptr;
    FileAsyncRequest request = makeRequest("bin.dat", kAsyncAllocNoFree, "ASYNCM3");
    api.callMain<int>(slot::AsyncReadMultiple, &request, 1, &control);
    expectEqual(api.callMain<int>(slot::AsyncSetPriority, control, 9), kOk, "AsyncSetPriority");
    expectEqual(finishJob(api, control, false), kOk, "AsyncFinish without waiting: raises the priority and answers Ok");
    for (int wait = 0; wait < 5000 && api.callMain<int>(slot::AsyncStatus, control) != kOk; ++wait) Sleep(1);
    void* data = nullptr;
    int size = 0;
    api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);

    expect(api.callMain<bool>(slot::AsyncSuspend), "AsyncSuspend");
    control = nullptr;
    api.callMain<int>(slot::AsyncReadMultiple, &request, 1, &control);
    Sleep(50);
    expect(api.callMain<int>(slot::AsyncStatus, control) != kOk, "a request waits while suspended");
    expect(api.callMain<bool>(slot::AsyncResume), "AsyncResume");
    expectEqual(finishJob(api, control), kOk, "and runs after it");
    api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
    api.callMain<void>(slot::FreeOptimalReadBuffer, data);
    api.callMain<void>(slot::AsyncRelease, control);

    api.callMain<bool>(slot::AsyncSuspend);
    control = nullptr;
    api.callMain<int>(slot::AsyncReadMultiple, &request, 1, &control);
    expectEqual(api.callMain<int>(slot::AsyncFlush), kOk, "AsyncFlush");
    expectEqual(api.callMain<int>(slot::AsyncStatus, control), static_cast<int>(AsyncStatus::Aborted), "aborts what was queued");
    api.callMain<void>(slot::AsyncRelease, control);
    api.callMain<bool>(slot::AsyncResume);

    unsigned short handle = 0;
    expectEqual(api.callMain<int>(slot::AsyncBeginRead, "bin.dat", &handle), kOk, "AsyncBeginRead");
    expectEqual(static_cast<int>(handle), 0xFFFF, "hands out the 'no file' handle");
    expectEqual(api.callMain<int>(slot::AsyncEndRead, handle), kOk, "AsyncEndRead");
    api.callMain<void>(slot::AsyncFinishAllWrites);
    api.callMain<void>(slot::RemoveSearchPaths, "ASYNCM3");
}


// ---------------------------------------------------------------------------------------------
// Milestone 4: the priority of search paths, key values, BuildSearchPaths and the subsystem objects

// The layout of KeyValues in the SDK and in the game (0x40 bytes), read here without the class.
struct RawKeyValues {
    int keyName;
    char* stringValue;
    wchar_t* wideValue;
    union {
        int intValue;
        float floatValue;
        void* pointerValue;
        unsigned char color[4];
    };
    char dataType;
    char hasEscapeSequences;
    char evaluateConditionals;
    char unused;
    RawKeyValues* peer;
    RawKeyValues* sub;
    RawKeyValues* chain;
};
static_assert(sizeof(RawKeyValues) == 0x40 && offsetof(RawKeyValues, dataType) == 0x20 && offsetof(RawKeyValues, peer) == 0x28, "the stock layout");

constexpr char kKeyValuesString = 1;

// The first difference between two trees, or an empty string. The key names are symbols of the shared table, so equal names are equal numbers.
std::string compareKeyValues(const RawKeyValues* stock, const RawKeyValues* ours, const std::string& at) {
    if (!stock || !ours) return stock == ours ? std::string() : at + ": one side is missing";
    if (stock->keyName != ours->keyName) return at + ": key name symbol";
    if (stock->dataType != ours->dataType) return at + ": data type " + std::to_string(stock->dataType) + " against " + std::to_string(ours->dataType);
    if (stock->hasEscapeSequences != ours->hasEscapeSequences || stock->evaluateConditionals != ours->evaluateConditionals) return at + ": flags";
    if (stock->dataType == kKeyValuesString) {
        const char* a = stock->stringValue ? stock->stringValue : "";
        const char* b = ours->stringValue ? ours->stringValue : "";
        if (std::strcmp(a, b) != 0) return at + ": string \"" + a + "\" against \"" + b + "\"";
    } else if (stock->dataType != 0 && stock->intValue != ours->intValue) {
        return at + ": value";
    }
    const std::string below = compareKeyValues(stock->sub, ours->sub, at + "/sub");
    return below.empty() ? compareKeyValues(stock->peer, ours->peer, at + "/peer") : below;
}

int countKeyValues(const RawKeyValues* node) {
    return node ? 1 + countKeyValues(node->sub) + countKeyValues(node->peer) : 0;
}

void testPriorityAndKeyValues(const Api& api, const Tree& tree) {
    section("search path priority, key values");
    const std::string a = tree.root + "\\m4\\a", b = tree.root + "\\m4\\b", c = tree.root + "\\m4\\c", d = tree.root + "\\m4\\d";
    for (const std::string& directory : {a, b, c, d}) fs::create_directories(directory);
    auto order = [&](const char* pathId) {
        char buffer[2048] = {};
        api.callMain<int>(slot::GetSearchPath, pathId, false, buffer, static_cast<int>(sizeof buffer));
        return std::string(buffer);
    };
    auto lower = [](std::string text) {
        for (char& character : text) character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        return text + "\\";
    };
    // Priority 6 (0xd), tail; priority 1 (3), tail; priority 6 head; priority 8 (0x11), head; priority 6 tail again.
    api.callMain<void>(slot::AddSearchPath, a.c_str(), "PRIO", 0xd);
    api.callMain<void>(slot::AddSearchPath, b.c_str(), "PRIO", 3);
    api.callMain<void>(slot::AddSearchPath, c.c_str(), "PRIO", 0xc);
    api.callMain<void>(slot::AddSearchPath, d.c_str(), "PRIO", 0x10);
    expectText(order("PRIO"), lower(b) + ";" + lower(c) + ";" + lower(a) + ";" + lower(d), "the list is ordered by priority, a head entry before its equals");
    api.callMain<void>(slot::AddSearchPath, b.c_str(), "PRIO", 0x10);   // present: it is added again at its new place
    expectText(order("PRIO"), lower(c) + ";" + lower(a) + ";" + lower(b) + ";" + lower(d), "an entry added again moves");
    api.callMain<void>(slot::RemoveSearchPathsByStoreId, 6 * 2);   // priority 6: a and c
    expectText(order("PRIO"), lower(b) + ";" + lower(d), "RemoveSearchPathsByStoreId removes one priority");
    api.callMain<void>(slot::RemoveSearchPaths, "PRIO");

    // Key values: a file with nested keys, comments and quoting, through slots 77, 76 and 78.
    const std::string kv = tree.root + "\\m4\\kv";
    fs::create_directories(kv);
    {
        std::ofstream file(kv + "\\sample.txt", std::ios::binary);
        file << "\"GameInfo\"\n{\n\t// a comment\n\tgame \"Sample\"\n\tcount 12\n\t\"FileSystem\"\n\t{\n\t\t\"SearchPaths\"\n\t\t{\n\t\t\tgame+mod\t|gameinfo_path|.\n\t\t}\n\t}\n}\n";
    }
    api.addSearchPath(kv, "KV");
    auto* loaded = api.callMain<RawKeyValues*>(slot::LoadKeyValuesNew, 0, "sample.txt", "KV");
    expect(loaded != nullptr, "slot 77 returns an object");
    if (loaded) {
        expectEqual(countKeyValues(loaded), 6, "the tree has six keys");
        expect(loaded->sub && loaded->sub->dataType == kKeyValuesString && std::strcmp(loaded->sub->stringValue, "Sample") == 0, "the first key holds its string");
        expect(loaded->sub && loaded->sub->peer && loaded->sub->peer->dataType == 2 && loaded->sub->peer->intValue == 12, "an integer is typed");
    }
    auto* missing = api.callMain<RawKeyValues*>(slot::LoadKeyValuesNew, 0, "nothere.txt", "KV");
    expect(missing != nullptr && missing->sub == nullptr, "slot 77 returns an empty object for a file that is missing");
    expect(api.callMain<bool>(slot::LoadKeyValuesInto, missing, 0, "sample.txt", "KV") && countKeyValues(missing->sub) == 5, "slot 76 loads into an object");
    expect(!api.callMain<bool>(slot::LoadKeyValuesInto, missing, 0, "nothere.txt", "KV"), "slot 76 fails for a file that is missing");
    expect(api.callMain<bool>(slot::LoadKeyValuesInto, missing, 0, "//KV/sample.txt", nullptr), "slot 76 takes a //path id/ prefix");
    expect(api.callMain<bool>(slot::LoadKeyValuesInto, missing, 0, "//*/sample.txt", "KV"), "slot 76 takes //*/ as no path id");
    char root[64] = {};
    expect(api.callMain<bool>(slot::ExtractRootKeyName, 0, root, size_t{64}, "sample.txt", "KV") && std::string(root) == "GameInfo", "slot 78 reads the root key name");
    expect(!api.callMain<bool>(slot::ExtractRootKeyName, 0, root, size_t{64}, "nothere.txt", "KV"), "slot 78 fails for a file that is missing");
    api.callMain<void>(slot::LoadCompiledKeyValues, 0, "archive.kvc");
    api.callMain<void>(slot::RemoveSearchPaths, "KV");
}

void testSubsystemObjects(const Api& api) {
    section("subsystem objects");
    void** addon = api.callMain<void**>(slot::GetAddonSystem);
    using ListAccessor = void* (*)(void*);
    for (const int accessor : {6, 7}) {
        void** list = reinterpret_cast<ListAccessor>((*reinterpret_cast<void***>(addon))[accessor])(addon) ? reinterpret_cast<void**>(reinterpret_cast<ListAccessor>((*reinterpret_cast<void***>(addon))[accessor])(addon)) : nullptr;
        expect(list != nullptr, "an Addon list accessor returns a list");
        if (!list) continue;
        void** head = reinterpret_cast<void**>(list[0]);
        expect(head != nullptr && head[0] == head && head[1] == head && list[1] == nullptr, "the list is empty: its head points to itself");
    }
    using IsKnown = bool (*)(void*, unsigned long long);
    expect(!reinterpret_cast<IsKnown>((*reinterpret_cast<void***>(addon))[12])(addon, 123456789ULL), "Addon slot 12 knows no addon");
    void** depot = api.callMain<void**>(slot::GetGameDepotSystem);
    using Count = int (*)(void*);
    expectEqual(reinterpret_cast<Count>((*reinterpret_cast<void***>(depot))[6])(depot), 0, "GameDepot slot 6 starts at zero");
    expect(reinterpret_cast<ListAccessor>((*reinterpret_cast<void***>(depot))[5])(depot) == static_cast<void*>(reinterpret_cast<char*>(depot) + 8), "GameDepot slot 5 is the list at +8");
}

void testAddonMountAndStdio(const Api& api, const Tree& tree) {
    section("Addon mount slot and the stdio layer");
    void** addon = api.callMain<void**>(slot::GetAddonSystem);
    using Mount = bool (*)(void*, const std::string&, void*, int, void*, int);
    const Mount mount = reinterpret_cast<Mount>((*reinterpret_cast<void***>(addon))[2]);
    unsigned char result[48] = {};
    expect(tree.pack.size() > 15, "the test path needs the heap layout");
    expect(!mount(addon, std::string(), result, 0, nullptr, 2), "an empty path is not mounted");
    // The Addon slot mounts GMA files only (a map or game pack is no addon), and only the files on the addon whitelist.
    const std::string addonPath = tree.root + "\\addon_mount_slot.gma";
    writeFile(addonPath, fixtures::buildGma({{"models/a.mdl", tree.packModel}}));
    expect(!mount(addon, tree.pack, result, 0, nullptr, 2), "the Addon slot refuses a pack that is not a GMA");
    expect(mount(addon, addonPath, result, 0, nullptr, 2), "the Addon slot mounts an addon given as std::string");
    expect(api.exists("models/a.mdl", "GAME"), "its files are found");
    api.callMain<bool>(slot::RemoveSearchPath, addonPath.c_str(), "GAME");

    const std::string path = tree.root + "\\m3\\stdio.txt";
    int64_t size = -1;
    void* f = api.callMain<void*>(slot::StdioFirst, path.c_str(), "wb", 0u, &size);
    expect(f != nullptr, "FS_fopen");
    expectEqual(api.callMain<size_t>(slot::StdioFirst + 7, "line one\nline two\n", size_t{18}, f), size_t{18}, "FS_fwrite");
    expectEqual(api.callMain<int>(slot::StdioFirst + 11, f), 0, "FS_fflush");
    expectEqual(api.callMain<int>(slot::StdioFirst + 10, f), 0, "FS_ferror");
    api.callMain<void>(slot::StdioFirst + 2, f);
    f = api.callMain<void*>(slot::StdioFirst, path.c_str(), "rb", 0u, &size);
    expect(f != nullptr && size == 18, "FS_fopen reports the size");
    char line[32];
    expect(api.callMain<char*>(slot::StdioFirst + 12, line, 32, f) == line && std::string(line) == "line one\n", "FS_fgets");
    expectEqual(api.callMain<int64_t>(slot::StdioFirst + 4, f), int64_t{9}, "FS_ftell");
    expectEqual(api.callMain<int>(slot::StdioFirst + 3, f, int64_t{5}, 0), 0, "FS_fseek");
    char four[8] = {};
    expectEqual(api.callMain<size_t>(slot::StdioFirst + 6, four, sizeof four, size_t{4}, f), size_t{4}, "FS_fread");
    expectEqual(std::string(four), std::string("one\n"), "reads from the new position");
    expectEqual(api.callMain<int>(slot::StdioFirst + 5, f), 0, "FS_feof is false before the end");
    api.callMain<void>(slot::StdioFirst + 2, f);
    expect(api.callMain<void*>(slot::StdioFirst, (tree.root + "\\none\\nothing").c_str(), "rb", 0u, nullptr) == nullptr, "FS_fopen of a missing file");

    struct _stat64 info = {};
    expectEqual(api.callMain<int>(slot::StdioFirst + 13, path.c_str(), &info, nullptr), 0, "FS_stat");
    expectEqual(static_cast<int64_t>(info.st_size), int64_t{18}, "with the size");
    WIN32_FIND_DATAA found = {};
    void* search = api.callMain<void*>(slot::StdioFirst + 15, (tree.root + "\\m3\\stdio.*").c_str(), &found);
    expect(search != INVALID_HANDLE_VALUE && std::string(found.cFileName) == "stdio.txt", "FS_FindFirstFile");
    expect(!api.callMain<bool>(slot::StdioFirst + 16, search, &found), "FS_FindNextFile at the end");
    expect(api.callMain<bool>(slot::StdioFirst + 17, search), "FS_FindClose");
    expectEqual(api.callMain<size_t>(slot::StdioLast, nullptr), size_t{512}, "FS_SectorSize");
}

template <class Stock>
std::string describe(const Stock& value) {
    if constexpr (std::is_same_v<Stock, std::string>) return value;
    else return std::to_string(static_cast<long long>(value));
}

// The size another handle finds: what has reached Windows of a file that is still being written.
long long sizeThroughSecondHandle(const std::string& path) {
    const HANDLE handle = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER size = {};
    GetFileSizeEx(handle, &size);
    CloseHandle(handle);
    return size.QuadPart;
}

// The same operations on the stock DLL and on ours, in directories of their own, must give the same results.

// BuildSearchPaths and the key-value slots on the real game folder, read only, compared with the stock DLL: the order of every path ID
// that the stock body fills, what a few names resolve to, and the key-value trees of the files the engine reads at start.
void compareBuildSearchPaths(const Api& stockApi, const Api& oursApi, const std::string& binDirectory) {
    section("BuildSearchPaths and key values on the game folder, compared with the stock DLL");
    const fs::path install = fs::path(binDirectory).parent_path().parent_path();
    if (!fs::exists(install / "garrysmod" / "gameinfo.txt")) {
        leaveOut(Needs::Game, "no game folder at " + install.string());
        return;
    }
    char previous[MAX_PATH];
    GetCurrentDirectoryA(sizeof previous, previous);
    SetCurrentDirectoryA(install.string().c_str());
    for (const Api* api : {&stockApi, &oursApi}) {
        api->callMain<void>(slot::RemoveAllSearchPaths);
        api->callMain<void>(slot::BuildSearchPaths, install.string().c_str(), "garrysmod");
    }
    auto listOf = [](const Api& api, const char* pathId, bool packs) {
        char buffer[16384] = {};
        api.callMain<int>(slot::GetSearchPath, pathId, packs, buffer, static_cast<int>(sizeof buffer));
        return std::string(buffer);
    };

    for (const char* pathId : {"GAME", "MOD", "MOD_WRITE", "DEFAULT_WRITE_PATH", "GAME_WRITE", "GAMEBIN", "garrysmod", "workshop", "thirdparty", "DOWNLOAD", "platform"})
        for (const bool packs : {false, true})
            expectText(listOf(oursApi, pathId, packs), listOf(stockApi, pathId, packs), std::string("search paths of ") + pathId + (packs ? " with packs" : ""));
    printf("  GAME: %s\n", listOf(oursApi, "GAME", true).c_str());

    for (const char* name : {"gameinfo.txt", "scripts/game_sounds_manifest.txt", "resource/gamemenu.res", "cfg/config.cfg", "lua/menu/menu.lua", "materials/dev/dev_measuregeneric01.vmt", "models/error.mdl", "cfg/mount.cfg"}) {
        expectText(oursApi.fullPath(name, "GAME"), stockApi.fullPath(name, "GAME"), std::string("full path of ") + name);
        expectEqual(oursApi.sizeOf(name, "GAME"), stockApi.sizeOf(name, "GAME"), std::string("size of ") + name);
    }

    for (const char* name : {"gameinfo.txt", "cfg/mount.cfg", "resource/gamemenu.res", "scripts/surfaceproperties.txt", "missing.txt"}) {
        auto* fromStock = stockApi.callMain<RawKeyValues*>(slot::LoadKeyValuesNew, 0, name, "GAME");
        auto* fromOurs = oursApi.callMain<RawKeyValues*>(slot::LoadKeyValuesNew, 0, name, "GAME");
        const std::string difference = compareKeyValues(fromStock, fromOurs, name);
        expect(difference.empty() && fromStock && fromOurs, std::string("key values of ") + name + " " + difference);
        if (fromOurs) printf("  %s: %d keys\n", name, countKeyValues(fromOurs->sub));
        char stockRoot[64] = {}, oursRoot[64] = {};
        const bool stockFound = stockApi.callMain<bool>(slot::ExtractRootKeyName, 0, stockRoot, size_t{64}, name, "GAME");
        const bool oursFound = oursApi.callMain<bool>(slot::ExtractRootKeyName, 0, oursRoot, size_t{64}, name, "GAME");
        expect(stockFound == oursFound && std::string(stockRoot) == oursRoot, std::string("root key name of ") + name + ": stock " + (stockFound ? "found" : "missing") + " \"" + stockRoot + "\" length " + std::to_string(std::strlen(stockRoot)) + ", ours " + (oursFound ? "found" : "missing") + " \"" + oursRoot + "\" length " + std::to_string(std::strlen(oursRoot)));
        if (fromStock && fromOurs && std::strcmp(name, "missing.txt") != 0) {
            auto* intoStock = stockApi.callMain<RawKeyValues*>(slot::LoadKeyValuesNew, 0, "empty", "GAME");
            auto* intoOurs = oursApi.callMain<RawKeyValues*>(slot::LoadKeyValuesNew, 0, "empty", "GAME");
            const bool stockLoaded = stockApi.callMain<bool>(slot::LoadKeyValuesInto, intoStock, 0, name, "GAME");
            const bool oursLoaded = oursApi.callMain<bool>(slot::LoadKeyValuesInto, intoOurs, 0, name, "GAME");
            expect(stockLoaded == oursLoaded && compareKeyValues(intoStock->sub, intoOurs->sub, name).empty(), std::string("slot 76 loads ") + name + " as the stock one");
        }
    }
    SetCurrentDirectoryA(previous);
}

// Names as Lua can write them: the game hands file.Find, file.Exists, file.IsDir and file.Size through with a slash in front, "." in
// the path or nothing at all. The order of the answers counts too: file.Find sorts by name or date, and equal dates keep theirs.
void compareNameForms(const Api& stockApi, const Api& oursApi, const Tree& tree) {
    section("unusual names compared with the stock DLL");
    const auto list = [](const Api& api, const char* wildcard, const char* pathId) {
        std::vector<std::string> names;
        FindHandle handle = kInvalidFindHandle;
        for (const char* name = api.callMain<const char*>(slot::FindFirstEx, wildcard, pathId, &handle); name; name = api.callMain<const char*>(slot::FindNext, handle))
            names.push_back(std::string(name) + (api.callMain<bool>(slot::FindIsDirectory, handle) ? "/ " : " "));
        if (handle != kInvalidFindHandle) api.callMain<void>(slot::FindClose, handle);
        // The folders at the root of a map's pack come in the stock DLL's hash order, which ours does not copy: compared as a set.
        const bool mapRoot = std::strcmp(pathId, "FORMMAP") == 0 && !std::strpbrk(std::strncmp(wildcard, "./", 2) == 0 ? wildcard + 2 : wildcard, "/\\");
        if (mapRoot) std::sort(names.begin(), names.end());
        std::string all;
        for (const std::string& name : names) all += name;
        return all;
    };
    const struct { const char* pathId; const std::string& root; } mounts[] = {{"FORMLOOSE", tree.loose}, {"FORMVPK", tree.pack}, {"FORMMAP", tree.mapA}};
    for (const auto& mount : mounts) {
        stockApi.addSearchPath(mount.root, mount.pathId);
        oursApi.addSearchPath(mount.root, mount.pathId);
        for (const char* wildcard : {"", "/", ".", "./", "/*", "./*", "/*.txt", "./*.txt", "/a.txt", "./a.txt", "/models/*", "./models/*", "models/./*", "models//*", "models/../*", "../*",
                                     "*/", "models/*/", "MODELS/*", "Models/*.MDL", "/maps/*", "./maps/*", "MAPS/*", "maps/./*", "materials/maps/*", "/materials/maps/*", "?", "**", "models", "/models", "models/.", "..", "models/..", "sub/.", "sub/..", " ", " *", "a.txt ", "a.txt.", "models.", ".a.txt", "\\*", "\\models\\*", "models\\", "materials/", "sub/./", "models/./.", "./."}) {
            const std::string stock = list(stockApi, wildcard, mount.pathId), own = list(oursApi, wildcard, mount.pathId);
            expect(stock == own, std::string("FindFirst \"") + wildcard + "\" in " + mount.pathId);
            if (stock != own) printf("    stock: %s\n    ours:  %s\n", stock.c_str(), own.c_str());
        }
        for (const char* name : {"", "/", ".", "./", "/a.txt", "./a.txt", "/models", "./models", "models/", "models/.", "/models/a.mdl", "./models/a.mdl", "models/./a.mdl", "models//a.mdl",
                                 "/maps/test.nav", "./maps/test.nav", "maps/./test.nav", "maps//test.nav", "MAPS/TEST.NAV", "a.txt/", "models/a.mdl/", "maps/test.nav/", "\\a.txt", "\\models\\a.mdl", "a.txt\\", "a.txt.", "a.txt ", " a.txt", "models/a.mdl.", "models/a.mdl ", "maps/test.nav.", "..", "models/..", "sub/.", "sub/..", "maps", "maps/.", "sub.", "sub ", "models.", "models ", "sub./deep.txt", "models./a.mdl", "models\\a.mdl", "MODELS/A.MDL", "sub//deep.txt", "maps\\test.nav", "sub/", "sub\\", "sub//", "Mixed/CaseFile.TXT"}) {
            const auto ask = [&](const Api& api) {
                void* file = api.open(name, "rb", mount.pathId);
                if (file) api.close(file);
                return std::string(file ? "opens, " : "does not open, ") + std::to_string(api.callBase<long>(baseslot::GetFileTime, name, mount.pathId)) + " " + api.fullPath(name, mount.pathId) + " " +
                       (api.exists(name, mount.pathId) ? "file " : "no file ") + (api.isDirectory(name, mount.pathId) ? "folder " : "no folder ") + std::to_string(api.sizeOf(name, mount.pathId));
            };
            const std::string stock = ask(stockApi), own = ask(oursApi);
            expect(stock == own, std::string("asking for \"") + name + "\" in " + mount.pathId);
            if (stock != own) printf("    stock: %s\n    ours:  %s\n", stock.c_str(), own.c_str());
        }
        stockApi.callMain<void>(slot::RemoveSearchPaths, mount.pathId);
        oursApi.callMain<void>(slot::RemoveSearchPaths, mount.pathId);
    }
}

void compareWithStock(const Api& stockApi, const Api& oursApi, const Tree& tree) {
    section("milestone 3 slots compared with the stock DLL");
    const std::string stockDir = tree.root + "\\cmp3_stock";
    const std::string oursDir = tree.root + "\\cmp3_ours";
    fs::create_directories(stockDir);
    fs::create_directories(oursDir);
    stockApi.addSearchPath(stockDir, "CMP3");
    oursApi.addSearchPath(oursDir, "CMP3");
    const auto both = [&](const char* what, auto&& probe) {
        const auto stockResult = probe(stockApi, stockDir);
        const auto oursResult = probe(oursApi, oursDir);
        expect(stockResult == oursResult, std::string("compared: ") + what);
        if (!(stockResult == oursResult)) printf("    stock: %s; ours: %s\n", describe(stockResult).c_str(), describe(oursResult).c_str());
    };
    const auto write = [](const Api& api, const char* name, const char* content) {
        void* file = api.open(name, "wb", "CMP3");
        if (!file) return false;
        api.write(content, static_cast<int>(std::strlen(content)), file);
        api.close(file);
        return true;
    };
    const auto recent = [](long when) { return static_cast<long long>(std::abs(static_cast<long long>(when) - static_cast<long long>(time(nullptr))) < 120); };

    both("IsFileImmediatelyAvailable of a missing file", [&](const Api& api, const std::string&) { return api.callMain<bool>(slot::IsFileImmediatelyAvailable, "nothing.txt", "CMP3") ? 1 : 0; });
    both("CreateDirHierarchy", [&](const Api& api, const std::string& dir) {
        api.callMain<void>(slot::CreateDirHierarchy, "A/B/C", "CMP3");
        return (fs::is_directory(dir + "\\a\\b\\c") ? 1 : 0) + (fs::is_directory(dir + "\\A\\B\\C") ? 2 : 0);
    });
    both("CreateDirHierarchy escaping", [&](const Api& api, const std::string& dir) {
        api.callMain<void>(slot::CreateDirHierarchy, "../esc_x", "CMP3");
        return fs::exists(fs::path(dir).parent_path() / "esc_x") ? 1 : 0;
    });
    both("RenameFile", [&](const Api& api, const std::string& dir) {
        write(api, "r1.txt", "abc");
        const bool renamed = api.callMain<bool>(slot::RenameFile, "r1.txt", "sub/r2.txt", "CMP3");
        return (renamed ? 1 : 0) + (fs::exists(dir + "\\sub\\r2.txt") ? 2 : 0) + (fs::exists(dir + "\\r1.txt") ? 4 : 0);
    });
    both("RenameFile of a missing file", [&](const Api& api, const std::string&) { return api.callMain<bool>(slot::RenameFile, "none.txt", "x.txt", "CMP3") ? 1 : 0; });
    both("RemoveFile of a file, twice, and of a directory", [&](const Api& api, const std::string& dir) {
        write(api, "d1.txt", "x");
        int outcome = api.callMain<bool>(slot::RemoveFile, "d1.txt", "CMP3") ? 1 : 0;
        outcome += api.callMain<bool>(slot::RemoveFile, "d1.txt", "CMP3") ? 2 : 0;
        outcome += api.callMain<bool>(slot::RemoveFile, "a/b/c", "CMP3") ? 4 : 0;
        outcome += fs::exists(dir + "\\a\\b\\c") ? 8 : 0;
        return outcome;
    });
    both("RemoveFile with a //id/ prefix", [&](const Api& api, const std::string&) {
        write(api, "d2.txt", "x");
        return api.callMain<bool>(slot::RemoveFile, "//CMP3/d2.txt", nullptr) ? 1 : 0;
    });
    both("GetFileTime of a missing file", [&](const Api& api, const std::string&) { return static_cast<long long>(api.callBase<long>(baseslot::GetFileTime, "none.txt", "CMP3")); });
    both("GetFileTime of a file", [&](const Api& api, const std::string&) {
        write(api, "t.txt", "x");
        return recent(api.callBase<long>(baseslot::GetFileTime, "t.txt", "CMP3"));
    });
    both("GetPathTime of a file", [&](const Api& api, const std::string&) { return recent(api.callMain<long>(slot::GetPathTime, "t.txt", "CMP3")); });
    both("IsFileWritable and SetFileWritable", [&](const Api& api, const std::string&) {
        int outcome = api.callBase<bool>(baseslot::IsFileWritable, "t.txt", "CMP3") ? 1 : 0;
        outcome += api.callBase<bool>(baseslot::SetFileWritable, "t.txt", false, "CMP3") ? 2 : 0;
        outcome += api.callBase<bool>(baseslot::IsFileWritable, "t.txt", "CMP3") ? 4 : 0;
        outcome += api.callBase<bool>(baseslot::SetFileWritable, "t.txt", true, "CMP3") ? 8 : 0;
        outcome += api.callBase<bool>(baseslot::IsFileWritable, "none.txt", "CMP3") ? 16 : 0;
        return outcome;
    });
    both("FileTimeToString", [&](const Api& api, const std::string&) {
        char text[64] = {};
        api.callMain<const char*>(slot::FileTimeToString, text, static_cast<int>(sizeof text), 1000000000L);
        return std::string(text);
    });
    both("FPrintf", [&](const Api& api, const std::string& dir) {
        void* file = api.open("p.txt", "wb", "CMP3");
        const int count = api.callMain<int>(slot::FPrintf, file, "%s-%d\n", "x", 7);
        api.close(file);
        return std::to_string(count) + ":" + readAllOf(dir + "\\p.txt");
    });
    // The stock table already holds names of its own, so the handles are compared relative to the first one: the
    // numbering of directory and file symbols must be the same.
    both("FindOrAddFileName handles", [&](const Api& api, const std::string&) {
        std::string handles;
        long long baseFile = -1, baseDirectory = -1;
        const auto add = [&](uint32_t handle) {
            const long long file = handle >> 16, directory = handle & 0xFFFF;
            if (baseFile < 0 && handle) baseFile = file, baseDirectory = directory;
            handles += handle ? std::to_string(file - baseFile) + "/" + std::to_string(directory - baseDirectory) + "," : "0,";
        };
        for (const char* name : {"models/a.mdl", "models\\A.MDL", "models/b.mdl", "sound/x.wav", "readme", "models/c/d.mdl"})
            add(api.callMain<uint32_t>(slot::FindOrAddFileName, name));
        add(api.callMain<uint32_t>(slot::FindFileName, "unknown.bin"));
        return handles;
    });
    both("String of a handle", [&](const Api& api, const std::string&) {
        const uint32_t handle = api.callMain<uint32_t>(slot::FindOrAddFileName, "Sound/Deep/Name.WAV");
        char name[64] = {};
        const bool ok = api.callMain<bool>(slot::String, &handle, name, static_cast<int>(sizeof name));
        return std::string(ok ? "1" : "0") + name;
    });
    both("GetSearchPath", [&](const Api& api, const std::string& dir) {
        const std::string second = dir + "_2";
        fs::create_directories(second);
        api.addSearchPath(second, "CMP3");
        api.addSearchPath(tree.pack, "CMP3");
        std::string joined;
        for (const bool packs : {false, true}) {
            char list[1024] = {};
            const int length = api.callMain<int>(slot::GetSearchPath, "CMP3", packs, list, static_cast<int>(sizeof list));
            std::string text = list;
            std::string lowerDir = dir, lowerSecond = second, lowerPack = tree.pack;
            for (std::string* path : {&lowerDir, &lowerSecond, &lowerPack}) std::transform(path->begin(), path->end(), path->begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const auto mask = [&](const std::string& what, const char* tag) {
                const size_t at = text.find(what);
                if (at != std::string::npos) text.replace(at, what.size(), tag);
            };
            mask(lowerSecond, "<second>");
            mask(lowerDir, "<dir>");
            mask(lowerPack, "<pack>");
            mask(std::string(tree.pack).replace(tree.pack.size() - 8, 4, ""), "<pack>");
            joined += std::to_string(length == static_cast<int>(std::strlen(list)) + 1 ? 1 : 0) + text + "|";
        }
        char none[16] = {};
        joined += std::to_string(api.callMain<int>(slot::GetSearchPath, "NOSUCH", false, none, static_cast<int>(sizeof none)));
        return joined;
    });
    both("FixUpPath", [&](const Api& api, const std::string&) {
        std::string joined;
        for (const char* path : {"Models/Props//Crate.MDL", "a\\\\b", "UPPER", ""}) {
            char out[128] = {};
            const bool ok = api.callMain<bool>(slot::FixUpPath, path, out, static_cast<int>(sizeof out));
            joined += std::string(ok ? "1" : "0") + out + "|";
        }
        return joined;
    });
    both("GetOptimalIOConstraints", [&](const Api& api, const std::string&) {
        unsigned a = 7, b = 7, c = 7;
        write(api, "rf.txt", "0123456789");
        void* file = api.open("rf.txt", "rb", "CMP3");
        const bool result = api.callMain<bool>(slot::GetOptimalIOConstraints, file, &a, &b, &c);
        api.close(file);
        return std::to_string(result) + "," + std::to_string(a) + "," + std::to_string(b) + "," + std::to_string(c);
    });
    both("memory file keys", [&](const Api& api, const std::string&) {
        FakeBacking backing;
        makeFake(backing, "dir\\mem.txt", "memory", 6);
        FakeBacking* existing = nullptr;
        api.callMain<bool>(slot::RegisterMemoryFile, &backing, &existing);
        std::string outcome;
        for (const char* name : {"dir/mem.txt", "Dir\\Mem.TXT", "DIR/MEM.TXT", "mem.txt"}) {
            void* file = api.open(name, "rb", nullptr);
            outcome += file ? "1" : "0";
            if (file) api.close(file);
        }
        outcome += api.exists("dir/mem.txt", nullptr) ? "e" : "n";
        outcome += std::to_string(api.sizeOf("dir/mem.txt", nullptr));
        api.callMain<void>(slot::UnregisterMemoryFile, &backing);
        outcome += api.open("dir/mem.txt", "rb", nullptr) ? "1" : "0";
        return outcome;
    });
    both("AsyncFinish without waiting", [&](const Api& api, const std::string&) {
        FileAsyncRequest request = makeRequest("rf.txt", kAsyncAllocNoFree, "CMP3");
        void* control = nullptr;
        api.callMain<int>(slot::AsyncReadMultiple, &request, 1, &control);
        const int result = finishJob(api, control, false);
        finishJob(api, control, true);
        void* data = nullptr;
        int size = 0;
        api.callMain<int>(slot::AsyncGetResult, control, &data, &size);
        api.callMain<void>(slot::FreeOptimalReadBuffer, data);
        api.callMain<void>(slot::AsyncRelease, control);
        return result;
    });
    both("AsyncWrite and AsyncAppend", [&](const Api& api, const std::string& dir) {
        void* control = nullptr;
        const int status = api.callMain<int>(slot::AsyncWrite, (dir + "\\aw.txt").c_str(), "async", 5, false, false, &control);
        finishJob(api, control, true);
        api.callMain<void>(slot::AsyncRelease, control);
        control = nullptr;
        const int appended = api.callMain<int>(slot::AsyncAppend, (dir + "\\aw.txt").c_str(), "++", 2, false, &control);
        finishJob(api, control, true);
        api.callMain<void>(slot::AsyncRelease, control);
        return std::to_string(status) + "," + std::to_string(appended) + "," + readAllOf(dir + "\\aw.txt");
    });
    both("WaitForResources group", [&](const Api& api, const std::string&) {
        float progress = 5.0f;
        bool complete = false;
        const bool ok = api.callMain<bool>(slot::GetWaitForResourcesProgress, 0, &progress, &complete);
        return std::to_string(api.callMain<int>(slot::WaitForResources, "x")) + std::to_string(ok) + std::to_string(progress) + std::to_string(complete) +
               std::to_string(api.callMain<int>(slot::GetDVDMode)) + std::to_string(api.callMain<int>(slot::HintResourceNeed, "x", 0));
    });

    // Files that are open for writing, as other handles and other programs meet them. The stock DLL writes through a stream
    // of the C runtime: fopen's sharing (others read and write, nobody deletes), a 32 KiB buffer, and every block of a file
    // opened to append at the end the file has then.
    both("two handles appending to one file", [&](const Api& api, const std::string& dir) {
        write(api, "two.txt", "start-");
        void* first = api.open("two.txt", "ab", "CMP3");
        void* second = api.open("two.txt", "ab", "CMP3");
        std::string outcome = std::string(first ? "first opens, " : "first refused, ") + (second ? "second opens: " : "second refused: ");
        if (first) api.write("a1-", 3, first), api.callBase<void>(baseslot::Flush, first);
        if (second) api.write("b1-", 3, second), api.callBase<void>(baseslot::Flush, second);
        if (first) api.write("a2-", 3, first), api.close(first);
        if (second) api.write("b2", 2, second), api.close(second);
        return outcome + readAllOf(dir + "\\two.txt");
    });
    both("truncating a file that is open to append", [&](const Api& api, const std::string& dir) {
        write(api, "again.txt", "old");
        void* first = api.open("again.txt", "ab", "CMP3");
        void* second = api.open("again.txt", "wb", "CMP3");
        std::string outcome = second ? "opens: " : "refused: ";
        if (second) api.write("new", 3, second), api.close(second);
        if (first) api.write("+", 1, first), api.close(first);
        return outcome + readAllOf(dir + "\\again.txt");
    });
    both("what other programs may do with a file that is open for writing", [&](const Api& api, const std::string& dir) {
        const std::string path = dir + "\\held.txt";
        void* file = api.open("held.txt", "wb", "CMP3");
        api.write("x", 1, file);
        std::string outcome = DeleteFileA(path.c_str()) ? "deleted" : "delete " + std::to_string(GetLastError());
        outcome += MoveFileA(path.c_str(), (path + ".moved").c_str()) ? ", renamed" : ", rename " + std::to_string(GetLastError());
        for (const DWORD share : {DWORD{FILE_SHARE_READ}, DWORD{FILE_SHARE_READ | FILE_SHARE_WRITE}}) {
            for (const DWORD access : {DWORD{GENERIC_READ}, DWORD{GENERIC_WRITE}}) {
                const HANDLE other = CreateFileA(path.c_str(), access, share, nullptr, OPEN_EXISTING, 0, nullptr);
                outcome += other != INVALID_HANDLE_VALUE ? ", opens" : ", open " + std::to_string(GetLastError());
                if (other != INVALID_HANDLE_VALUE) CloseHandle(other);
            }
        }
        api.close(file);
        return outcome;
    });
    both("what reaches the file before and after Flush", [&](const Api& api, const std::string& dir) {
        const std::string path = dir + "\\buffered.bin";
        const std::string bytes = patternBytes(40000, 5);
        std::string seen;
        const auto note = [&] { seen += std::to_string(sizeThroughSecondHandle(path)) + ","; };
        void* file = api.open("buffered.bin", "wb", "CMP3");
        note();
        api.write(bytes.data(), 100, file);
        note();   // still in the buffer
        api.callBase<void>(baseslot::Flush, file);
        note();
        api.write(bytes.data(), 40000, file);
        note();   // one buffer's worth went out, the rest waits
        seen += " Tell " + std::to_string(api.tell(file)) + ", Size " + std::to_string(api.sizeOfHandle(file)) + (api.atEnd(file) ? ", at the end, " : ", not at the end, ");
        api.seek(file, 50, SeekOrigin::Head);
        note();   // a seek empties the buffer
        api.write("!", 1, file);
        api.close(file);
        note();
        const std::string content = readAllOf(path);
        return seen + (content.size() == 40100 && content[50] == '!' && content.compare(100, 40000, bytes) == 0 ? " content as written" : " content differs");
    });
    both("Tell of a text file opened to append", [&](const Api& api, const std::string& dir) {
        write(api, "tell.txt", "12345");
        void* file = api.open("tell.txt", "at", "CMP3");
        std::string seen = std::to_string(api.tell(file)) + "/" + std::to_string(api.sizeOfHandle(file)) + (api.atEnd(file) ? "e," : "n,");
        api.write("a\nb\n", 4, file);
        seen += std::to_string(api.tell(file)) + (api.atEnd(file) ? "e," : "n,");
        api.callBase<void>(baseslot::Flush, file);
        seen += std::to_string(api.tell(file)) + ",";
        api.seek(file, 0, SeekOrigin::Head);
        api.write("c", 1, file);
        seen += std::to_string(api.tell(file)) + ",";
        api.close(file);
        return seen + readAllOf(dir + "\\tell.txt");
    });
    both("SetBufferSize 0 on a file that is being written", [&](const Api& api, const std::string& dir) {
        const std::string path = dir + "\\through.bin";
        void* file = api.open("through.bin", "wb", "CMP3");
        api.write("ab", 2, file);
        api.callMain<void>(slot::SetBufferSize, file, 0u);
        std::string seen = std::to_string(sizeThroughSecondHandle(path)) + ",";
        api.write("cde", 3, file);
        seen += std::to_string(sizeThroughSecondHandle(path)) + ",";
        api.callMain<void>(slot::SetBufferSize, file, 4096u);
        api.write("f", 1, file);
        seen += std::to_string(sizeThroughSecondHandle(path));
        api.close(file);
        return seen + ":" + readAllOf(path);
    });

    // Files that are open for reading. The stock DLL opens "rb" itself and lets others only read; every other read mode,
    // and "rb" when that open is refused, goes through fopen, which lets others write too. Nobody may delete or rename.
    both("what other programs may do with a file that is open for reading", [&](const Api& api, const std::string& dir) {
        const std::string path = dir + "\\shared.bin";
        write(api, "shared.bin", "0123456789");
        std::string seen;
        const auto fromOutside = [&] {
            const HANDLE writer = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            seen += writer != INVALID_HANDLE_VALUE ? " writer opens," : " writer " + std::to_string(GetLastError()) + ",";
            if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
            const HANDLE reader = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            seen += reader != INVALID_HANDLE_VALUE ? " reader opens," : " reader " + std::to_string(GetLastError()) + ",";
            if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader);
            if (MoveFileA(path.c_str(), (path + ".moved").c_str())) {
                seen += " renamed,";
                MoveFileA((path + ".moved").c_str(), path.c_str());
            } else {
                seen += " rename " + std::to_string(GetLastError()) + ",";
            }
            if (DeleteFileA(path.c_str())) {
                seen += " deleted;";
                writeFile(path, "0123456789");
            } else {
                seen += " delete " + std::to_string(GetLastError()) + ";";
            }
        };
        for (const char* mode : {"rb", "rt", "r", "rbb"}) {
            void* file = api.open("shared.bin", mode, "CMP3");
            seen += std::string(" ") + mode + (file ? ":" : " does not open:");
            fromOutside();
            if (file) api.close(file);
        }
        // A program that has the file open for writing does not keep "rb" from opening it.
        for (const DWORD share : {DWORD{FILE_SHARE_READ | FILE_SHARE_WRITE}, DWORD{FILE_SHARE_READ}, DWORD{0}}) {
            const HANDLE writer = CreateFileA(path.c_str(), GENERIC_WRITE, share, nullptr, OPEN_EXISTING, 0, nullptr);
            void* file = api.open("shared.bin", "rb", "CMP3");
            seen += file ? " rb beside a writer opens:" : " rb beside a writer does not open:";
            if (file) {
                char byte = 0;
                seen += api.read(&byte, 1, file) == 1 && byte == '0' ? " reads," : " does not read,";
                fromOutside();
                api.close(file);
            }
            if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        }
        return seen;
    });
}

#include "fstest_files_ahead.inc"
#include "fstest_lookup_cache.inc"

}   // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);   // a crash in a slot must not swallow the output so far
    std::string ourDll = "obj\\fs\\filesystem_stdio.dll";
    std::string stockDirectory = kDefaultStockDirectory;
    bool keep = false, noGame = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--dll" && i + 1 < argc) ourDll = argv[++i];
        else if (argument == "--stock-dir" && i + 1 < argc) stockDirectory = argv[++i];
        else if (argument == "--keep") keep = true;
        else if (argument == "--no-game") noGame = true;
        else {
            fprintf(stderr, "usage: fstest [--dll <ours>] [--stock-dir <GarrysMod\\bin\\win64>] [--no-game] [--keep]\n");
            return 2;
        }
    }

    AddVectoredExceptionHandler(1, &reportFault);
    Tree tree = buildTree();
    Module ours;
    if (!loadModule(fs::absolute(ourDll).string(), stockDirectory, ours)) {
        fprintf(stderr, "cannot load %s: %s\n", ourDll.c_str(), ours.error.c_str());
        return 2;
    }
    g_ourApis.push_back(ours.api);

    const Api& api = *ours.api;
    if (!std::getenv("FSTEST_ONLY_SUBSYSTEMS")) {
        testInterface(ours);
        testSearchPaths(api, tree);
        testFiles(api, tree);
        testWrites(api, tree);
        testPack(api, tree);
        testGma(api, tree);
        testMapInAddon(api, tree);
        testMapPack(api, tree);
        testSmallSlots(api, tree);
        testFind(api, tree);
        testBufferTransfers(api, tree);
        testAsync(api, tree);
        testThreads(api, tree);
        testFileManagement(api, tree);
        testMemoryFiles(api, tree);
        testAsyncWrites(api, tree);
        testFilesAhead(api, tree);
        testAddonMountAndStdio(api, tree);
        testPriorityAndKeyValues(api, tree);
        testSubsystemObjects(api);
        testLookupCache(api, tree);
    }

    // The conformance run needs our DLL in its initial state: a copy loaded under another name is a second instance.
    const fs::path freshDll = fs::path(tree.root) / "fresh" / "filesystem_stdio.dll";
    fs::create_directories(freshDll.parent_path());
    fs::copy_file(fs::absolute(ourDll), freshDll, fs::copy_options::overwrite_existing);
    // The copy reads through its own g64stream.dll, found next to it.
    fs::copy_file(fs::absolute(ourDll).parent_path().parent_path() / "g64stream.dll", freshDll.parent_path() / "g64stream.dll",
                  fs::copy_options::overwrite_existing);
    Module fresh;
    if (!loadModule(freshDll.string(), stockDirectory, fresh)) {
        fprintf(stderr, "cannot load the second instance: %s\n", fresh.error.c_str());
        return 2;
    }
    g_ourApis.push_back(fresh.api);
    // The first instance is done: it must not hold folders that the stock DLL and the second instance are about to remove.
    closeCachedFolders();
    testConformance(fresh, stockDirectory, tree, tree.root);

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    for (const std::string& part : g_leftOutOptional) printf("left out for data this install does not have: %s\n", part.c_str());
    for (const std::string& part : g_leftOutGame) printf("LEFT OUT for want of the game: %s\n", part.c_str());
    if (!keep) {
        closeCachedFolders();
        std::error_code ignored;
        fs::remove_all(tree.root, ignored);
    }
    if (g_failures != 0) return 1;
    return g_leftOutGame.empty() || noGame ? 0 : 3;
}
