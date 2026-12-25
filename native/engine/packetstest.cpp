// Offline test of engine/packets.h and engine/longframe.h: packetstest.exe
// In the installed engine.dll and client.dll the game's own functions answer first, then the rewritten ones are installed over
// them and have to answer the same.
#include <windows.h>
#include <malloc.h>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "longframe.h"
#include "packets.h"

static int g_fail;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static const std::wstring Game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";

template <class T> static void Poke(void* at, T value) { enginepatch::WriteCode(at, &value, sizeof value); }

static double Milliseconds(std::chrono::steady_clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

// ---- the entity copies ----------------------------------------------------------------------

struct CountingAllocator : packets::MemAlloc
{
    int allocated = 0, freed = 0;
    bool fail = false;
    size_t claimed = SIZE_MAX;   // what getSize answers at most
    Slots table = {};

    CountingAllocator()
    {
        table.alloc = [](packets::MemAlloc* self, size_t n) -> void* {
            auto* me = static_cast<CountingAllocator*>(self);
            if (me->fail) return nullptr;
            me->allocated++;
            return malloc(n);
        };
        table.free = [](packets::MemAlloc* self, void* p) { static_cast<CountingAllocator*>(self)->freed++; free(p); };
        table.getSize = [](packets::MemAlloc* self, void* p) { return (std::min)(_msize(p), static_cast<CountingAllocator*>(self)->claimed); };
        slots = &table;
    }
};

using CopyFn = bool (*)(packets::PackedEntity*, const void*, uint32_t);
struct Copy { uint32_t bytes; int32_t bits; bool ok; std::vector<uint8_t> data; bool operator==(const Copy&) const = default; };

static std::vector<Copy> RunCopies(CopyFn copy, packets::PackedEntity& entity, CountingAllocator& memory)
{
    std::mt19937 random(7);
    std::vector<uint8_t> source(4096);
    std::vector<Copy> results;
    uint32_t bytes = 0;
    for (int i = 0; i < 4000; i++)
    {
        for (uint8_t& b : source) b = uint8_t(random());
        if (random() % 4 == 0) bytes = random() % 4000;   // otherwise the size stays, as it does for an entity
        memory.fail = i % 401 == 400;
        if (i % 97 == 0 || memory.fail) entity.bits |= INT_MIN;   // marked as compressed: such a block is always replaced
        const bool ok = copy(&entity, source.data(), bytes);
        const uint8_t* data = static_cast<const uint8_t*>(entity.data);
        results.push_back({ bytes, entity.bits, ok, data ? std::vector<uint8_t>(data, data + bytes) : std::vector<uint8_t>() });
    }
    memory.fail = false;
    return results;
}

static double CopyBaselines(CopyFn copy, std::vector<packets::PackedEntity>& to, const std::vector<std::vector<uint8_t>>& from)
{
    double best = 1e9;
    for (int run = 0; run < 15; run++)
    {
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 0; i < to.size(); i++) copy(&to[i], from[i].data(), uint32_t(from[i].size()));
        best = (std::min)(best, Milliseconds(start));
    }
    return best;
}

static void TestCopies()
{
    puts("entity baseline copies (engine.dll 20A9D0)");
    // mapped without its imports: the allocator is the test's
    auto* engine = reinterpret_cast<unsigned char*>(LoadLibraryExW((Game + L"bin\\win64\\engine.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!engine) return Check(false, "engine.dll mapped");
    CountingAllocator memory;
    packets::MemAlloc* global = &memory;
    Poke(engine + packets::RvaMemAllocSlot, &global);
    const auto stock = reinterpret_cast<CopyFn>(engine + packets::AllocAndCopy.rva);

    packets::PackedEntity first = {}, second = {};
    const std::vector<Copy> expected = RunCopies(stock, first, memory);
    const int stockAllocated = memory.allocated;
    std::vector<std::vector<uint8_t>> from(2000);
    std::mt19937 random(3);
    for (auto& state : from) state.resize(100 + random() % 500);
    std::vector<packets::PackedEntity> to(from.size());
    const double stockMs = CopyBaselines(stock, to, from);

    Check(!packets::InstallCopy(engine), "installed over the known build");
    Check(packets::InstallCopy(engine) != nullptr, "not installed twice");
    memory.allocated = memory.freed = 0;
    const std::vector<Copy> ours = RunCopies(stock, second, memory);
    Check(ours == expected, "4,000 copies leave the same result, size and bytes");
    Check(memory.allocated < stockAllocated / 2, "blocks of the right size are kept");
    Check(memory.allocated - memory.freed == (second.data ? 1 : 0), "no block is lost");

    const uint8_t bytes[8] = {};
    stock(&second, bytes, 8);
    const int before = memory.allocated;
    memory.claimed = 4;   // a block smaller than the size the entity claims
    stock(&second, bytes, 8);
    Check(memory.allocated == before + 1, "a block smaller than the entity says is replaced");
    memory.claimed = SIZE_MAX;

    const double oursMs = CopyBaselines(stock, to, from);
    printf("  INFO  %zu entities copied: %.3f ms stock, %.3f ms rewritten\n", to.size(), stockMs, oursMs);
    Check(!packets::g_copyPatch.Remove() && enginepatch::MatchesBuild(engine, packets::AllocAndCopy), "removal restores the function");
    Poke<unsigned char>(engine + packets::AllocAndCopy.rva + 0x20, 0x90);
    Check(packets::InstallCopy(engine) != nullptr, "a changed byte is refused");
}

// ---- the ammunition limits ------------------------------------------------------------------

struct FakeConVar
{
    alignas(8) char bytes[0x90] = {};
    std::string text;
    void Set(const char* value, int number, float real)
    {
        text = value ? value : "";
        const char* at = value ? text.c_str() : nullptr;
        memcpy(bytes + packets::ConVarText, &at, sizeof at);
        memcpy(bytes + packets::ConVarInt, &number, sizeof number);
        memcpy(bytes + packets::ConVarFloat, &real, sizeof real);
        const char* self = bytes;
        memcpy(bytes + packets::ConVarParent, &self, sizeof self);
    }
};

using CarryFn = int (*)(const char*, int);

static double AskAllTypes(CarryFn carry, const char* ammoDef)
{
    double best = 1e9;
    for (int run = 0; run < 200; run++)
    {
        volatile int kept = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int type = 0; type < 256; type++) kept = carry(ammoDef, type);
        best = (std::min)(best, Milliseconds(start));
    }
    return best;
}

static void TestAmmoLimits()
{
    puts("ammunition limits (client.dll 1662E0)");
    // its CRT parses the numbers, so this one is loaded with its imports
    SetDllDirectoryW((Game + L"bin\\win64").c_str());
    auto* client = reinterpret_cast<unsigned char*>(LoadLibraryW((Game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    if (!client) return Check(false, "client.dll loaded");
    FakeConVar limit, carryVar;
    Poke<const char*>(client + packets::RvaMaxAmmoParent, limit.bytes);

    constexpr int Types = 40;
    std::vector<char> ammoDef(packets::AmmoSize * (Types + 2) + 64);
    memcpy(ammoDef.data() + packets::AmmoCount, &Types, sizeof Types);
    for (int type = 0; type < Types; type++)
    {
        const int carry = type % 3 == 0 ? -1 : type % 7 == 0 ? -2 : type * 30;
        const char* var = type % 6 == 0 ? carryVar.bytes : nullptr;
        char* const ammo = ammoDef.data() + size_t(type) * packets::AmmoSize;
        memcpy(ammo + packets::AmmoCarry, &carry, sizeof carry);
        memcpy(ammo + packets::AmmoCarryConVar, &var, sizeof var);
    }
    const auto stock = reinterpret_cast<CarryFn>(client + packets::MaxCarry.rva);
    const auto answers = [&] {
        std::vector<int> all;
        for (const char* text : { static_cast<const char*>(nullptr), "", "0", "9999", "99998", "99999", "100000", "123456789", "1234567890", "99999999999", "-1", " 12",
                                  "+5", "12abc", "abc", "007", "3.9", "-2147483649" })
            for (const int number : { 0, 1, -5, 99999, INT_MAX })
                for (const char* real : { static_cast<const char*>(nullptr), "", "36", "1e3", "2.75", "-4.5", "1e30", "nan" })
                    for (const float value : { 0.0f, 120.6f, -3.0f, NAN })
                    {
                        limit.Set(text, number, 0);
                        carryVar.Set(real, 0, value);
                        for (int type = -2; type < Types + 3; type++) all.push_back(stock(ammoDef.data(), type));
                    }
        limit.Set("9999", 9999, 9999);
        return all;
    };
    const std::vector<int> expected = answers();
    const double stockMs = AskAllTypes(stock, ammoDef.data());
    Check(!packets::InstallCarry(client), "installed over the known build");
    const std::vector<int> ours = answers();
    char what[96];
    snprintf(what, sizeof what, "%zu answers are the engine's own", expected.size());
    Check(ours == expected, what);
    const double oursMs = AskAllTypes(stock, ammoDef.data());
    printf("  INFO  256 ammunition types, %d of them known: %.4f ms stock, %.4f ms rewritten\n", Types, stockMs, oursMs);
    Check(!packets::g_carryPatch.Remove() && enginepatch::MatchesBuild(client, packets::MaxCarry), "removal restores the function");
}

// ---- the stacks of a long frame -------------------------------------------------------------

static void TestStacks()
{
    puts("long frame stacks");
    const auto stackOf = [](uint64_t leaf, int depth) {
        longframe::Stack s;
        s.count = depth;
        for (int i = 0; i < depth; i++) s.rip[i] = i ? 100 + i : leaf;
        return s;
    };
    longframe::ThreadStacks stacks;
    for (int i = 0; i < 3; i++) stacks.Add(stackOf(1, 5));
    for (int i = 0; i < 5; i++) stacks.Add(stackOf(2, 5));
    stacks.Add(stackOf(2, 4));
    longframe::Stack outer = stackOf(2, 20);
    stacks.Add(outer);
    outer.rip[longframe::KeyDepth] = 9;   // past the part that is compared
    stacks.Add(outer);
    stacks.Add({});
    const auto top = stacks.Top(3);
    Check(stacks.Samples() == 11, "empty stacks are not counted");
    Check(top.size() == 3 && top[0].samples == 5 && top[1].samples == 3 && top[2].samples == 2, "the most frequent stacks come first");
    stacks.Clear();
    Check(stacks.Samples() == 0 && stacks.Top(3).empty(), "cleared for the next frame");
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    TestCopies();
    TestAmmoLimits();
    TestStacks();
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail != 0;
}
