// The entity updates of a packet, read ahead by a worker while the game thread takes them one after the other.
//
// An entity that enters the view comes as the difference to its baseline. CL_CopyNewEntity (97BE0) merges the two into one
// property stream (RecvTable_MergeDeltas 1B1DE0), keeps it as the new baseline, and decodes it (RecvTable_Decode 1B1770): one
// call into the client for every property. When hundreds of entities enter in one packet, finding, merging and decoding their
// properties are milliseconds of arithmetic and waiting for memory that nobody can see.
//
// A worker walks the packet from its start. It passes updates of known entities, and merges and decodes those that enter into
// memory of its own. The game thread runs the shipped loop; at the two calls it looks whether the worker has the result:
//   - the merge is answered with a copy of the finished stream;
//   - the decode makes the calls into the client, in the shipped order with the shipped arguments, from the finished values.
//     Strings, arrays and Lua tables are decoded in their turn by the shipped functions.
//
// A result counts only if the packet position, the table and the baseline are those the game thread has come to by itself. The
// merge depends on nothing else, so a worker that took a wrong turn can only be useless. Where it is not sure (a damaged
// stream, a class without a baseline, an entity whose class it does not know) it stops, and the shipped functions do the rest of
// the packet, with their messages. The game thread never waits for a result: what is not ready, it does itself, and the
// worker passes it without work.
//
// What the worker reads does not change meanwhile: the packet, the baseline set in use (new baselines go to the other set), the
// baselines of the classes, and the tables. packetwindow.h ends the worker before the packet is left.
#pragma once
#pragma warning(disable : 4324)   // padded by alignas: wanted, the threads do not share cache lines
#include <atomic>
#include <cstdint>
#include <cstring>
#include <xmmintrin.h>   // the floating-point mode

#include "../core/g64core.h"
#include "deltamerge.h"
#include "packetwindow.h"

namespace packetreader
{
using deltamerge::BitBuffer;
using deltamerge::Decoder;
using deltamerge::Property;
using deltamerge::Table;
using enginepatch::At;
using enginepatch::FunctionSite;
using enginepatch::Method;
using packetwindow::MaxEntities;

constexpr FunctionSite Decode = { 0x1B1770, 0x393, 0xc6e88665bf86cbe0ull };
// Called from a worker, or done by the rewrite itself.
constexpr FunctionSite Relied[] = {
    { 0x1B5C50, 0x35, 0x28f5d425c5abecacull }, { 0x1B5C90, 0x58, 0xd42d3d61bb23b347ull }, { 0x1AFDD0, 0xBC, 0xb3f26224e35a17e3ull },   // the structs of a table
    { 0x1A9A50, 0x121, 0x473db7ad4cba06cfull }, { 0x1A9E70, 0x3D, 0xf615cc7600eacd54ull },       // decoding an integer, a number,
    { 0x1AA310, 0x3C, 0x7b343427ef277625ull }, { 0x1AA5A0, 0x4F, 0x8b9159af7ffa1f24ull },        // a vector, its first two numbers,
    { 0x1AA800, 0xE4, 0x80569b0d0782803eull }, { 0x1AADA0, 0x1DA, 0x50899f148e76a314ull },       // a string, an array,
    { 0x1AB5B0, 0x2A, 0x4662d40e291f7c0bull },                                                   // a Lua table
    { 0x1AB8E0, 0x1A8, 0xe141084b225d3cd9ull }, { 0x1ABA90, 0xD8, 0xfbf6d3e57f969f29ull },
    { 0x2B6470, 0x1C9, 0xfdab7c1cc2d6dcecull }, { 0x2B6B20, 0xC0, 0xe8acbfdc14ef91faull },
    { 0x1A7620, 0xD1, 0x1cb8ce528262d1eaull }, { 0x1A40F0, 0x98, 0xafd5afb7a2ee66adull },        // passing a Lua table,
    { 0x1A0FC0, 0x30, 0x6109732fb72bdd36ull }, { 0x1A1440, 0x30, 0xe4cc0a199bba21cfull },        // and its values by type
    { 0x1A16D0, 0x30, 0xd973451b35d597d3ull }, { 0x1A1A40, 0x30, 0x79aed52d69970a3bull }, { 0x1A1E50, 0x95, 0x87e78b478b663824ull },
    { 0x207240, 0x39, 0x86a310f650803a46ull }, { 0x206C00, 0x17, 0x422e0689fe02ba66ull }, { 0x20A680, 0xE, 0x2086b0869cbe831bull },   // a class's baseline
};
constexpr size_t MergeCallSite = 0x97ED7, DecodeCallSite = 0x97F92;
constexpr size_t RvaTableStructs = 0x1B5C50, RvaFindStructs = 0x1B5C90, RvaTableStructsSlots = 0x3DF1B8;
constexpr size_t RvaDecodeFunctions = 0x4F3858, RvaDecodedCount = 0x8AA83C;
constexpr size_t DecodeFunctionStride = 72;
constexpr size_t DecodeSites[] = { 0x1A9A50, 0x1A9E70, 0x1AA310, 0x1AA5A0, 0x1AA800, 0x1AADA0, 0, 0x1AB5B0 };   // by PropertyType

// The network string table of the class baselines, and the entry of each server class.
constexpr size_t SlotFindTable = 0x18, SlotUserData = 0x58, RvaUserData = 0x207240;
constexpr size_t StringDictionary = 0x50, SlotDictionaryEntry = 0x40, RvaDictionaryEntry = 0x206C00;
constexpr size_t ServerClassSize = 0x20, ServerClassClient = 0x00, ServerClassBaseline = 0x18;
constexpr int NoBaseline = 0xFFFF;
constexpr size_t ClientClassTable = 0x18;

// CRecvDecoder beyond what deltamerge.h reads
constexpr size_t DecoderStructs = 0x10, DecoderStructOfProperty = 0x78, DecoderReceivers = 0x1D8, DecoderReceiverCount = 0x1E8;
// RecvProp
constexpr size_t ReceiverProxy = 0x30, ReceiverOffset = 0x48;

constexpr int SerialBits = 10;
constexpr int MergedBytes = 0x8000;         // of the shipped buffer
constexpr int FewestUpdates = 64;           // an estimate of where waking a worker pays
constexpr int LongestNumber = 32;           // bits; the shipped bit reader gives up the game for more

struct Value   // a decoded property, or where it is in the merged stream
{
    const char* receiver;   // RecvProp; null when the client has none
    union
    {
        float numbers[3];   // also holds an integer
        int32_t at;
    };
    uint16_t property;
    uint8_t type;
    uint8_t structure;      // which of the table's structs holds it
};
static_assert(sizeof(Value) == 24);

struct Entering   // an entity that enters the view, ready for the game thread
{
    int start, end;         // its properties in the packet
    const Table* table;
    const uint32_t* baseline;
    int baselineBits, baselineEnd;
    int changed;            // what the merge returns
    const uint32_t* merged;
    int mergedBits;
    const Value* values;
    int valueCount;
};

struct Job
{
    BitBuffer packet;
    int headerBase, updates;
    const char* const* baselines;    // the set in use
    const char* classes;
    int classCount, classBits;
    char* classBaselines;            // the string table; null: not the known kind
    unsigned int floatMode;
};

constexpr size_t ArenaBytes = 8 << 20;
constexpr size_t LargestEntity = MergedBytes + deltamerge::MaxProperties * sizeof(Value) + 64;

// Written by the worker until the packet ends, except for `reached` and `stop`.
struct Ahead
{
    G64Counter running;
    Job job;
    alignas(64) std::atomic<int> ready;     // results the game thread may read
    alignas(64) std::atomic<int> reached;   // where in the packet the game thread is
    std::atomic<bool> stop;
    alignas(64) Entering entering[MaxEntities];
    alignas(64) char arena[ArenaBytes];
};
inline Ahead g_ahead;

inline const G64Core* g_core;
inline unsigned char* g_engine;
// The table of every entity that has entered the view since the start. Tables are part of client.dll, so none goes stale.
inline std::atomic<const Table*> g_tables[MaxEntities];

// ---------------------------------------------------------------- the worker

// The struct all shipped decode functions take (DecodeInfo); a CRecvProxyData is its first part.
struct PropertyDecode
{
    const char* receiver;
    union
    {
        float numbers[3];
        int32_t integer;
        const char* text;
    };
    int valueType;
    int unused;
    int element;
    int entity;
    char* structure;
    char* target;
    const Property* property;
    BitBuffer* stream;
    char textBuffer[0x200];
};
static_assert(offsetof(PropertyDecode, valueType) == 0x18 && offsetof(PropertyDecode, entity) == 0x24 && offsetof(PropertyDecode, stream) == 0x40);

using DecodeFn = void(PropertyDecode*);
inline DecodeFn* DecodeFunction(int type) { return At<DecodeFn*>(g_engine, RvaDecodeFunctions + type * DecodeFunctionStride); }

// The types whose value fits in a Value. The shipped functions decode them without a side effect when there is no receiver.
inline bool DecodedAhead(int type) { return type <= deltamerge::VectorXY; }

class Walker
{
public:
    explicit Walker(const Job& job) : job_(job), packet_(job.packet), entity_(job.headerBase) {}

    void Run()
    {
        for (int update = 0; update < job_.updates && !g_ahead.stop.load(std::memory_order_relaxed); update++)
            if (!ReadUpdate()) return;
    }

private:
    int Left() const { return packet_.bits - packet_.at; }

    bool Take(int bits, uint32_t& value)
    {
        if (Left() < bits) return false;
        value = bits ? deltamerge::ReadBits(packet_.words, packet_.at, bits) : 0;
        packet_.at += bits;
        return true;
    }

    // The distance to the next entity in 4, 8, 12 or 32 bits, then what happens to it.
    bool ReadUpdate()
    {
        static constexpr int DistanceBits[] = { 4, 8, 12, 32 };
        uint32_t size, distance, leaves, more;
        if (!Take(2, size) || !Take(DistanceBits[size], distance) || distance >= static_cast<uint32_t>(MaxEntities)) return false;
        entity_ += 1 + static_cast<int>(distance);
        if (entity_ >= MaxEntities || !Take(1, leaves) || !Take(1, more)) return false;
        if (leaves) return true;
        return more ? ReadEntering() : PassProperties(g_tables[entity_].load(std::memory_order_relaxed));
    }

    bool PassProperties(const Table* table)
    {
        if (!table || !table->decoder) return false;
        deltamerge::PropertyReader reader(packet_);
        while (reader.Next())
        {
            if (reader.Current() == deltamerge::NoProperty)
            {
                packet_.at = reader.At();
                return true;
            }
            const Property* const property = deltamerge::PropertyAt(*table->decoder, reader.Current());
            if (!property || !reader.Skip(*property)) return false;
        }
        return false;
    }

    bool ReadEntering()
    {
        uint32_t serverClass, serial;
        if (!Take(job_.classBits, serverClass) || !Take(SerialBits, serial) || serverClass >= static_cast<uint32_t>(job_.classCount)) return false;
        const char* const entry = job_.classes + serverClass * ServerClassSize;
        const char* const clientClass = At<const char*>(entry, ServerClassClient);
        const Table* const table = clientClass ? At<const Table*>(clientClass, ClientClassTable) : nullptr;
        if (!table || !table->decoder || table->decoder->count > deltamerge::MaxProperties) return false;
        if (packet_.at <= g_ahead.reached.load(std::memory_order_relaxed)) return PassProperties(table);

        BitBuffer baseline = {};
        if (!FindBaseline(entry, clientClass, baseline)) return PassProperties(table);
        if (ArenaBytes - used_ < LargestEntity) return false;
        return Merge(table, baseline);
    }

    // The entity's own baseline if it is of this class, else that of the class.
    bool FindBaseline(const char* serverClass, const char* clientClass, BitBuffer& baseline) const
    {
        constexpr size_t EntityClass = 0x08, EntityData = 0x40, EntityBits = 0x48;
        if (const char* const own = job_.baselines[entity_]; own && At<const char*>(own, EntityClass) == clientClass)
        {
            baseline.words = At<uint32_t*>(own, EntityData);
            baseline.bits = At<int>(own, EntityBits) & 0x7FFFFFFF;
        }
        else
        {
            const int index = At<int>(serverClass, ServerClassBaseline);
            if (!job_.classBaselines || index == NoBaseline) return false;
            int bytes = 0;
            baseline.words = Method<uint32_t*(char*, int, int*)>(job_.classBaselines, SlotUserData)(job_.classBaselines, index, &bytes);
            baseline.bits = bytes * 8;
        }
        return baseline.words != nullptr;
    }

    bool Merge(const Table* table, BitBuffer& baseline)
    {
        Entering& entering = g_ahead.entering[found_];
        entering.start = packet_.at;
        entering.table = table;
        entering.baseline = baseline.words;
        entering.baselineBits = baseline.bits;

        BitBuffer merged = { reinterpret_cast<uint32_t*>(g_ahead.arena + used_), MergedBytes, MergedBytes * 8 };
        deltamerge::PropertyReader before(baseline), now(packet_);
        deltamerge::PropertyWriter writer(merged);
        entering.changed = deltamerge::MergeStreams(*table->decoder, before, now, writer, nullptr);
        if (entering.changed < 0) return false;
        entering.baselineEnd = before.At();
        entering.end = packet_.at = now.At();
        entering.merged = merged.words;
        entering.mergedBits = writer.At();

        merged.bits = entering.mergedBits;
        const size_t valuesAt = (used_ + WholeWords(entering.mergedBits) + alignof(Value) - 1) & ~(alignof(Value) - 1);
        const auto values = reinterpret_cast<Value*>(g_ahead.arena + valuesAt);
        entering.values = values;
        entering.valueCount = DecodeValues(*table->decoder, merged, values);
        if (entering.valueCount < 0) return false;

        constexpr size_t CacheLine = 64;
        used_ = (valuesAt + entering.valueCount * sizeof(Value) + CacheLine - 1) & ~(CacheLine - 1);
        g_ahead.ready.store(++found_, std::memory_order_release);
        return true;
    }

    // The number of values, or -1 when the shipped function has to decode the stream.
    static int DecodeValues(const Decoder& decoder, BitBuffer& merged, Value* values)
    {
        const char* const* const receivers = At<const char* const*>(&decoder, DecoderReceivers);
        const uint32_t receiverCount = At<uint32_t>(&decoder, DecoderReceiverCount);
        const auto structures = At<const uint8_t*>(&decoder, DecoderStructOfProperty);
        PropertyDecode call = {};
        call.stream = &merged;

        deltamerge::PropertyReader reader(merged);
        for (int count = 0;; count++)
        {
            if (!reader.Next()) return -1;
            const uint32_t index = reader.Current();
            if (index == deltamerge::NoProperty) return count;
            const Property* const property = deltamerge::PropertyAt(decoder, index);
            if (!property || !reader.Skip(*property)) return -1;

            Value& value = values[count];
            value.receiver = index < receiverCount ? receivers[index] : nullptr;
            value.property = static_cast<uint16_t>(index);
            value.type = static_cast<uint8_t>(property->type);
            value.structure = structures[index];
            if (!DecodedAhead(property->type))
            {
                value.at = reader.Value();
                continue;
            }
            if (static_cast<uint32_t>(property->bits) > LongestNumber) return -1;
            call.property = property;
            merged.at = reader.Value();
            DecodeFunction(property->type)(&call);
            if (merged.overflow || merged.at != reader.At()) return -1;
            memcpy(value.numbers, call.numbers, sizeof value.numbers);
        }
    }

    static size_t WholeWords(int bits) { return static_cast<size_t>((bits + 31) >> 5) * sizeof(uint32_t); }

    const Job& job_;
    BitBuffer packet_;
    int entity_;
    int found_ = 0;
    size_t used_ = 0;
};

inline void WalkPacket(void*)
{
    const unsigned int floatMode = _mm_getcsr();
    _mm_setcsr(g_ahead.job.floatMode);
    Walker(g_ahead.job).Run();
    _mm_setcsr(floatMode);
}

// ---------------------------------------------------------------- the game thread

// The game thread's place among the results, and the one it is at.
inline int g_cursor;
inline const Entering* g_taken;
inline const uint32_t* g_takenInto;

inline const Entering* FindResult(int start)
{
    const int ready = g_ahead.ready.load(std::memory_order_acquire);
    while (g_cursor < ready && g_ahead.entering[g_cursor].start < start) g_cursor++;
    return g_cursor < ready && g_ahead.entering[g_cursor].start == start ? &g_ahead.entering[g_cursor] : nullptr;
}

inline int MergeDeltas(const Table* table, BitBuffer* oldState, BitBuffer* newState, BitBuffer* out, int objectId, int* changed, bool countStatistics)
{
    g_ahead.reached.store(newState->at, std::memory_order_relaxed);
    const Entering* const ready = FindResult(newState->at);
    const bool same = ready && ready->table == table && ready->baseline == oldState->words && ready->baselineBits == oldState->bits && !oldState->at &&
                      !out->at && out->bits == MergedBytes * 8 && !oldState->overflow && !newState->overflow && !*deltamerge::g_statisticsOn;
    if (!same)
        return reinterpret_cast<deltamerge::MergeFn*>(g_engine + deltamerge::MergeDeltas.rva)(table, oldState, newState, out, objectId, changed, countStatistics);

    memcpy(out->words, ready->merged, static_cast<size_t>((ready->mergedBits + 31) >> 5) * sizeof(uint32_t));
    oldState->at = ready->baselineEnd;
    newState->at = ready->end;
    out->at = ready->mergedBits;
    g_taken = ready;
    g_takenInto = out->words;
    return ready->changed;
}

// CRecvTable's stack of structs (CClientDatatableStack): where each part of the entity begins, as the client's table proxies say.
struct TableStructs
{
    const void* slots;
    const void* layout;
    char* places[64];
    char* entity;
    char state[0x10];
    int objectId;
    bool found;
    const Decoder* decoder;
};
static_assert(offsetof(TableStructs, entity) == 0x210 && offsetof(TableStructs, objectId) == 0x228 && offsetof(TableStructs, decoder) == 0x230);

// RecvTable_Decode of the stream `entering` holds the values of.
inline void StoreValues(const Entering& entering, char* entity, BitBuffer* stream, int objectId)
{
    const Decoder& decoder = *entering.table->decoder;
    TableStructs structs;
    reinterpret_cast<TableStructs* (*)(TableStructs*, const void*, char*, int)>(g_engine + RvaTableStructs)(
        &structs, reinterpret_cast<const char*>(&decoder) + DecoderStructs, entity, objectId);
    structs.decoder = &decoder;
    structs.slots = g_engine + RvaTableStructsSlots;
    reinterpret_cast<void (*)(TableStructs*, bool)>(g_engine + RvaFindStructs)(&structs, false);

    PropertyDecode call;
    int& decoded = At<int>(g_engine, RvaDecodedCount);
    for (const Value* value = entering.values, * const end = value + entering.valueCount; value != end; ++value)
    {
        char* const structure = structs.places[value->structure];
        call.receiver = structure ? value->receiver : nullptr;
        call.valueType = 1;
        call.entity = objectId;
        call.structure = structure;
        call.target = value->receiver ? structure + At<int>(value->receiver, ReceiverOffset) : nullptr;
        call.property = decoder.properties[value->property];
        call.stream = stream;
        if (DecodedAhead(value->type))
        {
            memcpy(call.numbers, value->numbers, sizeof call.numbers);   // behind a short value stands what was there before, as in the shipped loop
            if (call.receiver) At<void (*)(PropertyDecode*, char*, char*)>(call.receiver, ReceiverProxy)(&call, call.structure, call.target);
        }
        else
        {
            stream->at = value->at;
            DecodeFunction(value->type)(&call);
        }
        ++decoded;
    }
    stream->at = entering.mergedBits;
}

inline bool DecodeTable(const Table* table, char* entity, BitBuffer* stream, int objectId, bool countStatistics)
{
    if (static_cast<uint32_t>(objectId) < static_cast<uint32_t>(MaxEntities)) g_tables[objectId].store(table, std::memory_order_relaxed);
    const Entering* const taken = g_taken;
    g_taken = nullptr;
    if (!taken || taken->table != table || stream->words != g_takenInto || stream->at || *deltamerge::g_statisticsOn)
        return reinterpret_cast<bool (*)(const Table*, char*, BitBuffer*, int, bool)>(g_engine + Decode.rva)(table, entity, stream, objectId, countStatistics);
    StoreValues(*taken, entity, stream, objectId);
    return !stream->overflow;
}

// The class baselines if their string table is the known kind, whose lookups only read.
inline char* ClassBaselines(char* client)
{
    char* const tables = At<char*>(client, packetwindow::StringTables);
    char* const baselines = tables ? Method<char*(char*, const char*)>(tables, SlotFindTable)(tables, "instancebaseline") : nullptr;
    if (!baselines) return nullptr;
    const auto function = [](char* object, size_t slot) { return Method<const unsigned char>(object, slot); };
    char* const dictionary = At<char*>(baselines, StringDictionary);
    const bool known = function(baselines, SlotUserData) == g_engine + RvaUserData && dictionary &&
                       function(dictionary, SlotDictionaryEntry) == g_engine + RvaDictionaryEntry;
    return known ? baselines : nullptr;
}

inline void Begin(char* client, char* updates)
{
    g_cursor = 0;
    g_taken = nullptr;
    g_ahead.ready.store(0, std::memory_order_relaxed);
    // Without new baselines nothing is merged.
    if (!At<bool>(updates, packetwindow::UpdatesBaselines) || At<int>(updates, packetwindow::HeaderCount) < FewestUpdates || *deltamerge::g_statisticsOn) return;

    Job& job = g_ahead.job;
    job.packet = *At<const BitBuffer*>(updates, packetwindow::PacketBits);
    job.headerBase = At<int>(updates, packetwindow::HeaderBase);
    job.updates = At<int>(updates, packetwindow::HeaderCount);
    job.baselines = reinterpret_cast<const char* const*>(client + packetwindow::BaselineSets) + ptrdiff_t(At<int>(updates, packetwindow::BaselineSet)) * MaxEntities;
    job.classes = At<const char*>(client, packetwindow::Classes);
    job.classCount = At<int>(client, packetwindow::ClassCount);
    job.classBits = At<int>(client, packetwindow::ClassBits);
    job.classBaselines = ClassBaselines(client);
    job.floatMode = _mm_getcsr();
    if (job.packet.overflow || static_cast<uint32_t>(job.classBits) > 32) return;

    g_ahead.reached.store(-1, std::memory_order_relaxed);
    g_ahead.stop.store(false, std::memory_order_relaxed);
    g_core->Submit(&WalkPacket, nullptr, G64_FRAME, &g_ahead.running);
}

inline void End()
{
    g_taken = nullptr;
    if (!g_ahead.running.pending) return;
    g_ahead.stop.store(true, std::memory_order_relaxed);
    g_core->Wait(&g_ahead.running, G64_FRAME);
}

inline enginepatch::CallPatch g_mergePatch, g_decodePatch;
inline unsigned char* g_stubs;   // kept for the life of the process
inline constexpr packetwindow::Part g_part = { &Begin, &End };

// Between packets, as Install.
inline const char* Remove()
{
    const char* const merge = g_mergePatch.Remove();
    const char* const decode = g_decodePatch.Remove();
    const char* const window = packetwindow::Drop(g_part);
    return merge ? merge : decode ? decode : window;
}

// Game thread, between packets. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine, const G64Core* core)
{
    if (!core) return "the core is not loaded";
    if (g_mergePatch.Installed()) return "already installed";
    if (const char* why = deltamerge::Bind(engine)) return why;
    const bool knownMerge = deltamerge::g_patch.Installed() || enginepatch::MatchesBuild(engine, deltamerge::MergeDeltas);
    if (!knownMerge || !enginepatch::MatchesBuild(engine, Decode)) return "a function it replaces differs from the known build";
    for (const FunctionSite& site : Relied)
        if (!enginepatch::MatchesBuild(engine, site)) return "a function it relies on differs from the known build";
    g_engine = engine;
    for (int type = 0; type < deltamerge::PropertyTypes; type++)
        if (DecodeSites[type] && reinterpret_cast<const unsigned char*>(DecodeFunction(type)) != engine + DecodeSites[type])
            return "the property types differ from the known build";
    if (!g_stubs) g_stubs = enginepatch::AllocateNear(engine, 2 * enginepatch::AbsoluteJumpSize);
    if (!g_stubs) return "no memory near the module";
    g_core = core;
    if (const char* why = packetwindow::Add(engine, g_part)) return why;
    const bool written = g_mergePatch.Write(engine + MergeCallSite, g_stubs, reinterpret_cast<const void*>(&MergeDeltas)) &&
                         g_decodePatch.Write(engine + DecodeCallSite, g_stubs + enginepatch::AbsoluteJumpSize, reinterpret_cast<const void*>(&DecodeTable));
    if (written) return nullptr;
    Remove();
    return "a code page could not be unprotected";
}
}
