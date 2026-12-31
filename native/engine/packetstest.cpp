// Offline test of engine/packets.h, deltamerge.h, interptime.h, savedreferences.h and longframe.h: packetstest.exe
// In the installed engine.dll and client.dll the game's own functions answer first, then the rewritten ones are installed over
// them and have to answer the same.
#include <windows.h>
#include <malloc.h>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "deltamerge.h"
#include "interptime.h"
#include "longframe.h"
#include "packets.h"
#include "savedreferences.h"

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

static void TestCopies(unsigned char* engine)
{
    puts("entity baseline copies (engine.dll 20A9D0)");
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

// ---- the merge of a baseline and the changes to it ------------------------------------------

namespace merging
{
using namespace deltamerge;

constexpr size_t RvaWarning = 0x398CD0, RvaError = 0x398CF0;          // imports of tier0
constexpr size_t RvaLowBits = 0xDBCF80, RvaOneBit = 0xDBBE80;         // tables engine.dll fills when it starts
constexpr size_t PropertyName = 0x48;

std::string g_messages;
jmp_buf g_afterError;

void LogMessage(const char* format, va_list values)
{
    char text[512];
    vsnprintf(text, sizeof text, format, values);
    g_messages += text;
}
void Warn(const char* format, ...)
{
    va_list values;
    va_start(values, format);
    LogMessage(format, values);
    va_end(values);
}
// The engine's Error does not come back. No C++ object is alive in the frames that are left.
void Fail(const char* format, ...)
{
    va_list values;
    va_start(values, format);
    LogMessage(format, values);
    va_end(values);
    reinterpret_cast<_JUMP_BUFFER*>(g_afterError)->Frame = 0;   // no unwinding: the engine is only mapped
    longjmp(g_afterError, 1);
}

struct TestTable
{
    std::vector<std::unique_ptr<Property>> properties;
    std::vector<const Property*> list;
    Decoder decoder = {};
    Table table = {};
    std::string name = "DT_Test";
    const char* tableName = nullptr;
};

Property RandomProperty(std::mt19937& random, bool withLuaTables, bool withoutBits)
{
    Property property = {};
    static constexpr int Types[] = { Int, Int, Int, Float, Float, Vector, VectorXY, String };
    property.type = Types[random() % std::size(Types)];
    property.bits = withoutBits && random() % 40 == 0 ? 0 : 1 + int(random() % 32);
    if (property.type == Int) property.flags = random() % 6 == 0 ? FlagVarInt | int(random() % 2) : int(random() % 2);
    else
    {
        static constexpr int Flags[] = { 0, 0, FlagCoord, FlagNoScale, FlagNormal, FlagCoordMultiplayer, FlagCoordMultiplayerLow, FlagCoordMultiplayerWhole,
                                         FlagCoord | FlagNormal, FlagNoScale | 1 };
        property.flags = Flags[random() % std::size(Flags)];
    }
    if (withLuaTables && random() % 30 == 0) property.type = LuaTable;
    const char* const name = "m_test";
    memcpy(reinterpret_cast<char*>(&property) + PropertyName, &name, sizeof name);
    return property;
}

std::unique_ptr<TestTable> RandomTable(std::mt19937& random, int count, bool withLuaTables, bool withGaps)
{
    auto made = std::make_unique<TestTable>();
    const auto add = [&](const Property& property) { made->properties.push_back(std::make_unique<Property>(property)); return made->properties.back().get(); };
    for (int i = 0; i < count; i++)
    {
        Property* const property = add(RandomProperty(random, withLuaTables, withGaps));
        if (random() % 25 == 0)
        {
            const Property* const element = add(RandomProperty(random, false, false));
            property->type = Array;
            property->element = element;
            property->elements = 1 + int(random() % 12);
        }
        if (withGaps && random() % 60 == 0) property->type = random() % 2 ? int(DataTable) : 8 + int(random() % 3);
        made->list.push_back(withGaps && random() % 60 == 0 ? nullptr : property);
    }
    made->decoder.properties = made->list.data();
    made->decoder.count = count;
    made->table.decoder = &made->decoder;
    made->tableName = made->name.c_str();
    memcpy(reinterpret_cast<char*>(&made->table) + 0x18, &made->tableName, sizeof made->tableName);
    return made;
}

struct Stream
{
    std::vector<uint32_t> words = std::vector<uint32_t>(1 << 15);
    int at = 0;
    void Put(uint32_t value, int bits)
    {
        for (int i = 0; i < bits; i++, at++) words[at >> 5] = (words[at >> 5] & ~(1u << (at & 31))) | (value >> i & 1) << (at & 31);
    }
};

void PutRandom(Stream& to, std::mt19937& random, int bits)
{
    for (; bits > 0; bits -= 32) to.Put(random(), (std::min)(bits, 32));
}

void PutFloat(Stream& to, std::mt19937& random, const Property& property)
{
    if (property.flags & FlagCoord)
    {
        const uint32_t parts = random() % 4;
        to.Put(parts, 2);
        PutRandom(to, random, (parts ? 1 : 0) + (parts & 1 ? 14 : 0) + (parts & 2 ? 5 : 0));
    }
    else if (property.flags & FlagsCoordMultiplayer)
    {
        const uint32_t inside = random() % 2, whole = random() % 2;
        const int wholeBits = whole ? (inside ? 11 : 14) : 0;
        to.Put(inside | whole << 1, 2);
        if (property.flags & FlagCoordMultiplayerWhole) PutRandom(to, random, whole ? 1 + wholeBits : 0);
        else PutRandom(to, random, 1 + wholeBits + (property.flags & FlagCoordMultiplayer ? 5 : 3));   // with the sign and the fraction
    }
    else PutRandom(to, random, property.flags & FlagNoScale ? 32 : property.flags & FlagNormal ? 12 : property.bits);
}

void PutValue(Stream& to, std::mt19937& random, const Property& property)
{
    switch (property.type)
    {
    case Int:
        if (!(property.flags & FlagVarInt)) return PutRandom(to, random, property.bits);
        for (int more = int(random() % 5); more >= 0; more--) to.Put((random() & 0x7F) | (more ? 0x80 : 0), 8);
        return;
    case Float: return PutFloat(to, random, property);
    case Vector:
        PutFloat(to, random, property);
        PutFloat(to, random, property);
        if (property.flags & FlagNormal) to.Put(random(), 1);
        else PutFloat(to, random, property);
        return;
    case VectorXY:
        PutFloat(to, random, property);
        return PutFloat(to, random, property);
    case String:
    {
        const uint32_t length = random() % 5 ? random() % 20 : random() % 300;
        to.Put(length, 9);
        return PutRandom(to, random, int(length) * 8);
    }
    case Array:
    {
        int lengthBits = 1;
        for (int n = property.elements; n >>= 1;) lengthBits++;
        const uint32_t length = random() % (property.elements + 1);
        to.Put(length, lengthBits);
        for (uint32_t i = 0; i < length; i++) PutValue(to, random, *property.element);
        return;
    }
    case LuaTable: return to.Put(random() % 2 << 12, 13);   // an empty one
    default: return;
    }
}

std::vector<int> RandomChoice(std::mt19937& random, const TestTable& table, int percent)
{
    std::vector<int> chosen;
    for (int i = 0; i < int(table.list.size()); i++)
        if (int(random() % 100) < percent) chosen.push_back(i);
    return chosen;
}

Stream RandomStream(std::mt19937& random, const TestTable& table, const std::vector<int>& chosen, bool oddHeaders = false)
{
    Stream made;
    PutRandom(made, random, int(random() % 70));   // it starts anywhere
    const int start = made.at;
    int last = -1;
    for (const int i : chosen)
    {
        const uint32_t distance = uint32_t(i - last - 1);
        int size = distance < 16 ? 0 : distance < 256 ? 1 : 2;
        if (oddHeaders && random() % 8 == 0) size = (std::min)(3, size + 1 + int(random() % 2));   // longer than needed
        static constexpr int Bits[] = { 4, 8, 12, 32 };
        made.Put(1u | size << 1, 3);
        made.Put(distance, Bits[size]);
        if (table.list[i]) PutValue(made, random, *table.list[i]);
        last = i;
    }
    made.Put(0, 1);
    made.words.push_back(uint32_t(start));   // where it starts, for BufferOver
    return made;
}

struct Outcome
{
    bool returned = false;
    int count = 0;
    int positions[3] = {};
    bool overflows[3] = {};
    uint64_t written = 0, changed = 0;   // hashes of the whole output buffer and the whole list
    std::string messages;
    bool operator==(const Outcome&) const = default;
};

struct Case
{
    const TestTable* table;
    Stream before, now;
    int beforeBits, nowBits, outAt, outBits;
    bool noOldState, wantsChanged, statistics;
};

BitBuffer BufferOver(std::vector<uint32_t>& words, int at, int bits) { return { words.data(), (bits + 7) / 8, bits, at, false, false, "test" }; }

int CallMerge(MergeFn* merge, const Case& c, BitBuffer* before, BitBuffer* now, BitBuffer* out, int* changed, bool& returned)
{
#pragma warning(suppress : 4611)   // no object is destroyed between setjmp and longjmp
    if (setjmp(g_afterError)) return 0;
    const int count = merge(&c.table->table, before, now, out, -1, changed, c.statistics);
    returned = true;
    return count;
}

Outcome Run(MergeFn* merge, Case& c)
{
    Outcome result;
    std::vector<uint32_t> written(size_t(c.outBits >> 5) + 200, 0xA5C3F01Eu);
    std::vector<int> changed(MaxProperties, -7);
    BitBuffer before = BufferOver(c.before.words, int(c.before.words.back()), c.beforeBits), now = BufferOver(c.now.words, int(c.now.words.back()), c.nowBits);
    BitBuffer out = BufferOver(written, c.outAt, c.outBits);
    g_messages.clear();
    result.count = CallMerge(merge, c, c.noOldState ? nullptr : &before, &now, &out, c.wantsChanged ? changed.data() : nullptr, result.returned);
    const BitBuffer* const buffers[] = { &before, &now, &out };
    for (int i = 0; i < 3; i++) result.positions[i] = buffers[i]->at, result.overflows[i] = buffers[i]->overflow;
    const auto hash = [](const auto& list) { return enginepatch::Fnv1a(reinterpret_cast<const unsigned char*>(list.data()), list.size() * sizeof list[0]); };
    result.written = hash(written);
    result.changed = hash(changed);
    result.messages = g_messages;
    return result;
}

double MergeAll(MergeFn* merge, std::vector<Case>& cases)
{
    std::vector<uint32_t> written(1 << 14);
    double best = 1e9;
    for (int run = 0; run < 15; run++)
    {
        const auto start = std::chrono::steady_clock::now();
        for (Case& c : cases)
        {
            BitBuffer before = BufferOver(c.before.words, int(c.before.words.back()), c.beforeBits), now = BufferOver(c.now.words, int(c.now.words.back()), c.nowBits);
            BitBuffer out = BufferOver(written, 0, 1 << 18);
            merge(&c.table->table, &before, &now, &out, -1, nullptr, true);
        }
        best = (std::min)(best, Milliseconds(start));
    }
    return best;
}

void TestBitCopies()
{
    std::mt19937 random(5);
    std::vector<uint32_t> from(40), expected(40), written(40);
    bool same = true;
    for (int i = 0; i < 200000; i++)
    {
        for (uint32_t& word : from) word = random();
        for (size_t w = 0; w < written.size(); w++) written[w] = expected[w] = random();
        const int count = int(random() % 400), fromAt = int(random() % 200), toAt = int(random() % 200);
        for (int bit = 0; bit < count; bit++)
        {
            const uint32_t value = from[(fromAt + bit) >> 5] >> ((fromAt + bit) & 31) & 1, mask = 1u << ((toAt + bit) & 31);
            uint32_t& word = expected[(toAt + bit) >> 5];
            word = value ? word | mask : word & ~mask;
        }
        BitWriter writer(written.data(), toAt);
        writer.Copy(from.data(), fromAt, count);
        writer.Finish();
        same &= written == expected;
    }
    Check(same, "200,000 bit runs of any length and place are copied, and nothing around them changes");
}

// Every case first on the shipped function, then on the rewrite. How many of them it did itself comes from counting the others.
int g_handedBack;
MergeFn* g_trampoline;
int CountHandedBack(const Table* table, BitBuffer* oldState, BitBuffer* newState, BitBuffer* out, int objectId, int* changed, bool countStatistics)
{
    g_handedBack++;
    return g_trampoline(table, oldState, newState, out, objectId, changed, countStatistics);
}

void Test(unsigned char* engine)
{
    puts("merge of baselines and changes (engine.dll 1B1DE0)");
    TestBitCopies();
    const auto warn = &Warn;
    const auto fail = &Fail;
    Poke(engine + RvaWarning, warn);
    Poke(engine + RvaError, fail);
    for (int i = 0; i <= 32; i++) Poke(engine + RvaLowBits + i * 4, i ? ~0u >> (32 - i) : 0u);
    for (int i = 0; i < 32; i++) Poke(engine + RvaOneBit + i * 4, 1u << i);

    std::mt19937 random(11);
    std::vector<std::unique_ptr<TestTable>> tables;
    enum Kind { Clean, OddHeaders, Damaged, Gaps, SmallOutput, Special, Kinds };
    static constexpr const char* KindNames[Kinds] = { "clean streams", "headers longer than needed", "damaged streams",
                                                      "properties without a decoder", "full output buffers", "no old state, statistics" };
    constexpr int PerKind = 6000;
    std::vector<Case> cases;
    std::vector<Outcome> expected;
    const auto shipped = reinterpret_cast<MergeFn*>(engine + MergeDeltas.rva);
    const auto makeCase = [&](Kind kind, int i) {
        if (i % 40 == 0) tables.push_back(RandomTable(random, i % 400 == 0 ? 3000 : 1 + int(random() % 400), kind == Clean, kind == Gaps));
        const TestTable& table = *tables.back();
        Case c = { &table, RandomStream(random, table, RandomChoice(random, table, int(random() % 101)), kind == OddHeaders),
                   RandomStream(random, table, RandomChoice(random, table, i % 9 ? int(random() % 30) : int(random() % 101)), kind == OddHeaders) };
        c.beforeBits = (c.before.at + 31) & ~31;
        c.nowBits = random() % 2 ? c.now.at : (c.now.at + 7) & ~7;
        c.outAt = int(random() % 100);
        c.outBits = c.before.at + c.now.at + 4096;   // room for longer headers
        c.wantsChanged = random() % 2;
        if (kind == Damaged)
        {
            Stream& hit = random() % 2 ? c.before : c.now;
            for (int n = int(random() % 3); n >= 0; n--) hit.words[random() % ((hit.at >> 5) + 1)] ^= 1u << random() % 32;
            if (random() % 3 == 0) (random() % 2 ? c.beforeBits : c.nowBits) = int(random() % (hit.at + 1));
        }
        if (kind == SmallOutput) c.outBits = c.outAt + int(random() % (c.before.at + 40));
        if (kind == Special) { c.noOldState = random() % 2; c.statistics = random() % 2; }
        return c;
    };

    for (int kind = 0; kind < Kinds; kind++)
        for (int i = 0; i < PerKind; i++)
        {
            Case c = makeCase(Kind(kind), i);
            // a stream whose start lies behind its end is no case the engine can make
            c.beforeBits = (std::max)(c.beforeBits, int(c.before.words.back()));
            c.nowBits = (std::max)(c.nowBits, int(c.now.words.back()));
            // Kept small: only the words in use, and the start behind them.
            for (Stream* stream : { &c.before, &c.now })
            {
                const uint32_t start = stream->words.back();
                stream->words.resize((stream->at >> 5) + 80);
                stream->words.back() = start;
            }
            expected.push_back(Run(shipped, c));
            cases.push_back(std::move(c));
        }

    // As large as a weapon: the same properties in every baseline, other values, and a few changes each.
    std::vector<Case> weapons;
    auto weaponTable = RandomTable(random, 180, false, false);
    const std::vector<int> inBaseline = RandomChoice(random, *weaponTable, 45), changing = RandomChoice(random, *weaponTable, 6);
    for (int i = 0; i < 1170; i++)
    {
        Case c = { weaponTable.get(), RandomStream(random, *weaponTable, inBaseline), RandomStream(random, *weaponTable, changing) };
        c.beforeBits = c.before.at;
        c.nowBits = c.now.at;
        for (Stream* stream : { &c.before, &c.now })
        {
            const uint32_t start = stream->words.back();
            stream->words.resize((stream->at >> 5) + 3);
            stream->words.back() = start;
            stream->words.shrink_to_fit();   // side by side, as the engine's blocks are
        }
        weapons.push_back(std::move(c));
    }
    const double shippedMs = MergeAll(shipped, weapons);

    const char* const why = Install(engine);
    Check(!why, why ? why : "installed over the known build");
    if (why) return;
    Check(Install(engine) != nullptr, "not installed twice");
    g_trampoline = g_shipped;
    g_shipped = &CountHandedBack;
    for (int kind = 0; kind < Kinds; kind++)
    {
        g_handedBack = 0;
        int different = 0, messages = 0, errors = 0;
        for (int i = kind * PerKind; i < (kind + 1) * PerKind; i++)
        {
            const Outcome ours = Run(shipped, cases[i]);
            different += !(ours == expected[i]);
            messages += !ours.messages.empty();
            errors += !ours.returned;
        }
        char what[200];
        snprintf(what, sizeof what, "%d merges of %s are the engine's own (%d with a message, %d ended by Error, %d handed back)",
                 PerKind, KindNames[kind], messages, errors, g_handedBack);
        Check(!different, what);
        if (kind == Clean) Check(!g_handedBack, "clean streams are never handed back");
    }
    // The statistics are counted by the shipped function.
    Poke<unsigned char>(engine + RvaStatisticsOn, 1);
    g_handedBack = 0;
    BitBuffer before = BufferOver(weapons[0].before.words, int(weapons[0].before.words.back()), weapons[0].beforeBits);
    BitBuffer now = BufferOver(weapons[0].now.words, int(weapons[0].now.words.back()), weapons[0].nowBits);
    std::vector<uint32_t> written(1 << 14);
    BitBuffer out = BufferOver(written, 0, 1 << 18);
    std::vector<char> noWatcher(0x300);   // the decoder is read as far as its watcher, which is not there
    memcpy(noWatcher.data(), &weaponTable->decoder, sizeof weaponTable->decoder);
    weaponTable->table.decoder = reinterpret_cast<const Decoder*>(noWatcher.data());
    shipped(&weaponTable->table, &before, &now, &out, -1, nullptr, true);
    Check(g_handedBack == 1, "with statistics on, the shipped function runs");
    Poke<unsigned char>(engine + RvaStatisticsOn, 0);

    g_shipped = g_trampoline;
    const double oursMs = MergeAll(shipped, weapons);
    printf("  INFO  %zu entities of about %d bits merged: %.3f ms shipped, %.3f ms rewritten\n", weapons.size(), weapons[0].beforeBits, shippedMs, oursMs);
    Check(!g_patch.Remove() && enginepatch::MatchesBuild(engine, MergeDeltas), "removal restores the function");
    Poke<unsigned char>(engine + Inlined[0].rva + 0x20, 0x90);
    Check(Install(engine) != nullptr, "a changed byte in the bit copy is refused");
}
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

static void TestAmmoLimits(unsigned char* client)
{
    puts("ammunition limits (client.dll 1662E0)");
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

// ---- numbers as text ------------------------------------------------------------------------

using SetLocaleFn = const char* (*)(int category, const char* locale);
constexpr size_t RvaSetLocale = 0x60D100;

static void TestNumbers(unsigned char* client)
{
    puts("numbers as text (the CRT of client.dll)");
    if (const char* why = packets::BindNumbers(client)) return Check(false, why);
    std::vector<std::string> texts = { "0", "-0", "0.1", "-1", "66", "33.3", ".5", "5.", ".", "-", "-.", "", " 1",
                                       "1 ", "+1", "1e3", "1.5e-3", "0x10", "inf", "nan", "1..2", "1.2.3", "--1",
                                       "999999999999999", "9999999999999999", "0.000000000000001", "0.0000000000000001", "123456.789012345", "16777217",
                                       "0.30000001192092896", "1,5", "1.5f" };
    std::mt19937 random(21);
    for (int i = 0; i < 300000; i++)
    {
        std::string text(random() % 8 == 0, '-');
        for (int digits = int(random() % 17); digits > 0; digits--) text += char('0' + random() % 10);
        if (random() % 3) text.insert(text.begin() + ptrdiff_t(random() % (text.size() + 1)), '.');
        texts.push_back(std::move(text));
    }
    const auto setLocale = reinterpret_cast<SetLocaleFn>(client + RvaSetLocale);
    for (const char* locale : { "C", "German_Germany.1252" })   // the second writes a comma for the point
    {
        if (!setLocale(LC_ALL, locale)) { Check(false, "locale set"); continue; }
        size_t different = 0;
        for (const std::string& text : texts)
        {
            const float ours = packets::ParseFloat(text.c_str()), theirs = static_cast<float>(packets::g_atof(text.c_str()));
            different += memcmp(&ours, &theirs, sizeof ours) != 0;
        }
        char what[120];
        snprintf(what, sizeof what, "%zu texts give the CRT's number in the locale %s", texts.size(), locale);
        Check(!different, what);
    }
    setLocale(LC_ALL, "C");
}

// ---- the interpolation time -----------------------------------------------------------------

static void TestInterpTime(unsigned char* client)
{
    puts("interpolation time (client.dll 2060E0, 205BA0, 205DD0)");
    using namespace interptime;
    FakeConVar interp, ratio, updateRate, lowest, highest;
    // Its functions as the game has them: GetFloat of cl_interp and cl_interp_ratio go through the shipped entries.
    std::vector<const void*> interpFunctions(SlotGetFloat / 8 + 1), ratioFunctions(interpFunctions.size());
    interpFunctions.back() = client + InterpMinimum.rva;
    ratioFunctions.back() = client + InterpRatio.rva;
    const auto asVariable = [](FakeConVar& variable, const void* const* functions) { memcpy(variable.bytes, &functions, sizeof functions); };
    asVariable(interp, interpFunctions.data());
    asVariable(ratio, ratioFunctions.data());
    Poke<const char*>(client + RvaInterpVar, interp.bytes);
    Poke<const char*>(client + RvaInterpRatioVar, ratio.bytes);
    const auto setLookedUp = [&](bool minimum, bool maximum, bool rate) {
        Poke<const char*>(client + RvaTimeUpdateRate, updateRate.bytes);
        Poke<const char*>(client + RvaRatioLowest, minimum ? lowest.bytes : nullptr);
        Poke<const char*>(client + RvaRatioHighest, maximum ? highest.bytes : nullptr);
        Poke<const char*>(client + RvaMinimumUpdateRate, rate ? updateRate.bytes : nullptr);
        Poke<const char*>(client + RvaMinimumRatio, minimum ? lowest.bytes : nullptr);
    };
    // The guards of the shipped lookups by name: done, so a variable that is not there stays unknown.
    for (const size_t guard : { size_t(0x9543E8), size_t(0x954228), size_t(0x954238), size_t(0x954248), size_t(0x954258) }) Poke<int>(client + guard, INT_MIN);

    const auto time = reinterpret_cast<TimeFn*>(client + InterpTime.rva);
    const auto getRatio = reinterpret_cast<GetFloatFn*>(client + InterpRatio.rva);
    const auto getMinimum = reinterpret_cast<GetFloatFn*>(client + InterpMinimum.rva);
    static constexpr const char* Texts[] = { nullptr, "", "0", "-1", "1", "2", "0.1", "0.03", "33", "66.6",
                                             "-1.0", "nan", "1e2", "abc", " 3", "-0.5", "100000000000000000000" };
    static constexpr float Numbers[] = { 0.0f, -1.0f, 0.1f, 66.0f, 2.0f, -0.0f, NAN, INFINITY };
    const auto answers = [&] {
        std::mt19937 random(17);
        std::vector<uint32_t> all;
        const auto keep = [&](float answer) { uint32_t bits; memcpy(&bits, &answer, sizeof bits); all.push_back(bits); };
        for (int i = 0; i < 200000; i++)
        {
            for (FakeConVar* variable : { &interp, &ratio, &updateRate, &lowest, &highest })
            {
                variable->Set(Texts[random() % std::size(Texts)], 0, Numbers[random() % std::size(Numbers)]);
            }
            const uint32_t known = random() % 16;
            setLookedUp(!(known == 0 || known == 3), known != 1, known != 2);
            keep(time());
            keep(getRatio(ratio.bytes));
            keep(getMinimum(interp.bytes));
        }
        return all;
    };
    const auto askOften = [&] {
        setLookedUp(true, true, true);
        interp.Set("0.1", 0, 0.1f);
        ratio.Set("2", 2, 2);
        updateRate.Set("66", 66, 66);
        lowest.Set("1", 1, 1);
        highest.Set("2", 2, 2);
        double best = 1e9;
        volatile float kept = 0;
        for (int run = 0; run < 50; run++)
        {
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < 1170; i++) kept = time();
            best = (std::min)(best, Milliseconds(start));
        }
        return best;
    };
    const std::vector<uint32_t> expected = answers();
    const double shippedMs = askOften();
    const char* const why = Install(client);
    Check(!why, why ? why : "installed over the known build");
    if (why) return;
    const std::vector<uint32_t> ours = answers();
    char what[96];
    snprintf(what, sizeof what, "%zu answers are the engine's own, bit for bit", expected.size());
    Check(ours == expected, what);
    const double oursMs = askOften();
    printf("  INFO  1,170 questions: %.4f ms shipped, %.4f ms rewritten\n", shippedMs, oursMs);
    Check(!Remove() && enginepatch::MatchesBuild(client, InterpTime) && enginepatch::MatchesBuild(client, InterpRatio) && enginepatch::MatchesBuild(client, InterpMinimum),
          "removal restores the functions");
}

// ---- the saved Lua references ---------------------------------------------------------------

namespace references
{
using namespace savedreferences;

// Every call the client makes into Lua or an entity's Lua objects is written down here.
std::string g_calls;
int32_t g_nextReference;

void Note(const char* format, ...)
{
    char line[64];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    g_calls += line;
}

struct FakeObject
{
    void* functions[0x640 / sizeof(void*)] = {};
    void Set(size_t slot, const void* function) { functions[slot / sizeof(void*)] = const_cast<void*>(function); }
};
template <class Function> const void* Code(Function* function) { return reinterpret_cast<const void*>(function); }

struct LuaObject
{
    FakeObject* functions;
    int number;
    bool usable;
};

struct Entity
{
    alignas(8) char bytes[0x9A0] = {};
    LuaObject table, entity;
    int32_t index;
    uint32_t handle;
    char* Address() { return bytes; }
};
Entity* EntityOf(char* address) { return reinterpret_cast<Entity*>(address); }

class World
{
public:
    static constexpr int Indices = 600;

    explicit World(unsigned char* client) : client_(client)
    {
        lua_.Set(VPop, Code(+[](char*, int count) { Note("pop %d;", count); }));
        lua_.Set(VReferencePush, Code(+[](char*, int32_t reference) { Note("push %d;", reference); }));
        lua_.Set(VReferenceFree, Code(+[](char*, int32_t reference) { Note("free %d;", reference); }));
        lua_.Set(VReferenceCreate, Code(+[](char*) { Note("create %d;", g_nextReference); return g_nextReference++; }));
        object_.Set(VSetFromStack, Code(+[](LuaObject* self, int at) { Note("set %d from %d;", self->number, at); self->usable = true; }));
        object_.Set(VGetMember, Code(+[](LuaObject* self, const char* name, char*) { Note("member %s of %d;", name, self->number); }));
        object_.Set(VPush, Code(+[](LuaObject* self) { Note("push object %d;", self->number); }));
        object_.Set(VIsTable, Code(+[](LuaObject* self) { return self->usable; }));
        object_.Set(VIsValid, Code(+[](LuaObject* self) { return self->usable; }));
        entity_.Set(VGetHandle, Code(+[](char* self) -> const uint32_t* { return &EntityOf(self)->handle; }));
        entity_.Set(VGetLuaTable, Code(+[](char* self) { return &EntityOf(self)->table; }));
        entity_.Set(VGetLuaEntity, Code(+[](char* self) { return &EntityOf(self)->entity; }));
        networkable_.Set(VEntityIndex, Code(+[](char* self) { return EntityOf(self - Networkable)->index; }));
        Poke(client_ + RvaLua, &luaPointer_);
        Poke(client_ + RvaEntityList, slots_.data());
        SetLuaState(1);
    }

    void SetLuaState(int32_t state) { Poke(client_ + RvaLuaState, state); }

    Entity* At(int index) { return entities_[index].get(); }

    void Create(int index, bool usable)
    {
        Destroy(index);
        auto made = std::make_unique<Entity>();
        made->index = index;
        made->handle = uint32_t(index) | ++serials_[index] << SerialShift;
        made->table = { &object_, index * 2, usable };
        made->entity = { &object_, index * 2 + 1, usable };
        Put(made->Address(), 0, &entity_);
        Put(made->Address(), Networkable, &networkable_);
        Put(made->Address(), LuaTable, &made->table);
        Put(made->Address(), LuaEntity, &made->entity);
        Put(Slot(index), SlotEntity, made->Address());
        Put(Slot(index), SlotSerial, serials_[index]);
        entities_[index] = std::move(made);
    }

    void Destroy(int index)
    {
        Put<char*>(Slot(index), SlotEntity, nullptr);
        Put(Slot(index), SlotSerial, ++serials_[index]);
        entities_[index].reset();
    }

private:
    template <class T> static void Put(char* base, size_t offset, T value) { memcpy(base + offset, &value, sizeof value); }
    char* Slot(int index) { return slots_.data() + size_t(index) * SlotSize; }

    unsigned char* client_;
    FakeObject lua_, object_, entity_, networkable_;
    FakeObject* luaPointer_ = &lua_;
    std::vector<char> slots_ = std::vector<char>(Slots * SlotSize);
    std::vector<uint32_t> serials_ = std::vector<uint32_t>(Indices);
    std::vector<std::unique_ptr<Entity>> entities_ = std::vector<std::unique_ptr<Entity>>(Indices);
};

using RestoreFn = bool (*)(char*);
using SaveFn = void (*)(char*);

std::string ListAsText(unsigned char* client)
{
    std::string text;
    Entry* const head = enginepatch::At<Entry*>(client, RvaListHead);
    uint64_t count = 0;
    for (Entry* entry = head->next; entry != head; entry = entry->next, count++)
    {
        char line[96];
        snprintf(line, sizeof line, "%d %d %d %d %x|", entry->luaState, entry->tableReference, entry->entityReference, entry->entityIndex, entry->handle);
        text += entry->next->previous == entry ? line : "broken|";
    }
    return text + (count == enginepatch::At<uint64_t>(client, RvaListCount) ? "" : "wrong count");
}

struct Outcome
{
    std::string calls, lists;
    size_t restored = 0;
    bool operator==(const Outcome&) const = default;
};

// Entities that come, go, save and ask again in any order, and Lua started anew now and then. The list goes on from what it holds.
Outcome Play(unsigned char* client, World& world, unsigned seed, int steps)
{
    const auto restore = reinterpret_cast<RestoreFn>(client + RestoreSite.rva);
    const auto save = reinterpret_cast<SaveFn>(client + SaveSite.rva);
    std::mt19937 random(seed);
    Outcome outcome;
    g_calls.clear();
    int32_t luaState = enginepatch::At<int32_t>(client, RvaLuaState);
    for (int step = 0; step < steps; step++)
    {
        const int index = int(random() % World::Indices);
        const unsigned choice = random() % 1000;
        if (choice < 3) world.SetLuaState(++luaState);
        else if (choice < 4 && luaState > 1) world.SetLuaState(--luaState);
        else if (choice < 120) world.Destroy(index);
        else if (choice < 250) world.Create(index, random() % 4 != 0);
        else if (Entity* const entity = world.At(index))
        {
            if (choice < 310) entity->index = -1;
            if (choice < 320) entity->entity.usable = false;
            if (choice < 550) save(entity->Address());
            else outcome.restored += restore(entity->Address());
        }
        else if (choice < 300) save(nullptr), restore(nullptr);
        if (step % 500 == 0) outcome.lists += ListAsText(client) + "\n";
    }
    outcome.calls = g_calls;
    outcome.lists += ListAsText(client);
    return outcome;
}

Outcome PlayFromEmpty(unsigned char* client, unsigned seed)
{
    World world(client);
    g_nextReference = 1;
    // An entity that asks under a new Lua state empties the list of all others.
    world.Create(0, false);
    world.SetLuaState(1000000);
    reinterpret_cast<RestoreFn>(client + RestoreSite.rva)(world.At(0)->Address());
    world.SetLuaState(1);
    return Play(client, world, seed, 60000);
}

// 400 new entities ask for their Lua objects, are saved and ask again, with 2,000 entries in the list.
double TimePacket(unsigned char* client)
{
    constexpr int Kept = 2000, Fresh = 400;
    World world(client);
    world.SetLuaState(2000000);
    world.Create(0, true);
    const auto restore = reinterpret_cast<RestoreFn>(client + RestoreSite.rva);
    const auto save = reinterpret_cast<SaveFn>(client + SaveSite.rva);
    restore(world.At(0)->Address());
    Entity* const entity = world.At(0);
    for (int i = 1; i <= Kept; i++)
    {
        entity->index = World::Indices + i;
        entity->handle = uint32_t(entity->index) | 1u << SerialShift;
        save(entity->Address());
    }
    double best = 1e9;
    for (int run = 0; run < 20; run++)
    {
        for (int i = 1; i <= Fresh; i++) world.Create(i, true);
        const auto start = std::chrono::steady_clock::now();
        for (int i = 1; i <= Fresh; i++)
        {
            restore(world.At(i)->Address());
            save(world.At(i)->Address());
        }
        best = (std::min)(best, Milliseconds(start));
    }
    return best;
}

void Test(unsigned char* client)
{
    puts("saved Lua references (client.dll 1BA360, 1BC260)");
    constexpr unsigned Seeds[] = { 1, 2, 3 };
    std::vector<Outcome> expected;
    for (unsigned seed : Seeds) expected.push_back(PlayFromEmpty(client, seed));
    const double shippedMs = TimePacket(client);

    const char* const why = Install(client);
    Check(!why, why ? why : "installed over the known build, with 2,400 entries in the list");
    if (why) return;
    Check(Install(client) != nullptr, "not installed twice");
    size_t restored = 0;
    bool same = true;
    for (size_t i = 0; i < std::size(Seeds); i++)
    {
        const Outcome ours = PlayFromEmpty(client, Seeds[i]);
        same = same && ours == expected[i];
        restored += ours.restored;
    }
    char what[160];
    snprintf(what, sizeof what, "180,000 steps make the same calls into Lua in the same order and leave the same list (%zu restored)", restored);
    Check(same, what);
    Check(restored > 1000, "and entities get their Lua objects back in them");

    // Installed in the middle: the list the shipped functions left is taken over.
    Remove();
    World world(client);
    g_nextReference = 1;
    Play(client, world, 9, 20000);
    const std::string between = ListAsText(client);
    Check(!Install(client) && ListAsText(client) == between, "installing leaves the list as it is");
    const double oursMs = TimePacket(client);
    printf("  INFO  400 new entities beside 2,000 entries: %.3f ms shipped, %.3f ms rewritten\n", shippedMs, oursMs);
    Check(!Remove() && enginepatch::MatchesBuild(client, RestoreSite) && enginepatch::MatchesBuild(client, SaveSite), "removal restores the functions");
}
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
    // mapped without its imports: the allocator and the messages are the test's
    auto* engine = reinterpret_cast<unsigned char*>(LoadLibraryExW((Game + L"bin\\win64\\engine.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES));
    // its CRT parses the numbers, so this one is loaded with its imports
    SetDllDirectoryW((Game + L"bin\\win64").c_str());
    auto* client = reinterpret_cast<unsigned char*>(LoadLibraryW((Game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(engine && client, "engine.dll mapped, client.dll loaded");
    if (!engine || !client) return 1;
    TestCopies(engine);
    merging::Test(engine);
    TestAmmoLimits(client);
    TestNumbers(client);
    TestInterpTime(client);
    references::Test(client);
    TestStacks();
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail != 0;
}
