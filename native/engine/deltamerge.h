// RecvTable_MergeDeltas (engine.dll 1B1DE0): an entity that enters the view comes as the difference to its baseline, and this
// function writes the two as one complete property stream. When a thousand weapons enter at once, it copies every property of
// a thousand baselines, 32 bits at a time and with a new header for each.
//
// A property stream is: 1, the distance from the previous property's index, the value; and so on, ended by a 0. A header
// therefore stays right as long as its property still follows the same one. The rewrite only finds where properties end, and
// copies every run of properties whose headers stay right as one piece.
//
// The result is the shipped function's, bit for bit: the merged stream, the positions of all three buffers, the list of changed
// properties and their number. Streams with an error, a property without a decoder or with a value of no bits, a
// full output buffer, and the data table statistics go to the shipped function from the start, so its messages and its overflow handling stay.
// No state is kept between calls, so any thread may run it, as before.
#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>

#include "detour.h"

namespace deltamerge
{
using enginepatch::FunctionSite;

constexpr FunctionSite MergeDeltas = { 0x1B1DE0, 0x983, 0x7a2ec7e7c1e3a051ull };
constexpr size_t MergeDeltasMoved = 7;
// What the rewrite does itself: the bit copy, the long form of a header, and the lengths of these property types.
constexpr FunctionSite Inlined[] = {
    { 0x2B7E60, 0x27E, 0x66e6f44547a77919ull }, { 0x2B7200, 0x9C, 0x3f6868c15d0bf0f9ull },
    { 0x1A9DF0, 0x55, 0x9b9c1726a4e5ab96ull }, { 0x1AA0C0, 0x158, 0x4aed259254782f1ull }, { 0x1AA4E0, 0x61, 0x4114d175d9824ba4ull },
    { 0x1AA6F0, 0x2A, 0xa3e7000d808df612ull }, { 0x1AAB30, 0x95, 0x622bbb4724c61c8full },
    { 0x1AB440, 0x12F, 0x5bad893f0c2b6608ull }, { 0x1B3460, 0x13, 0x43eb4edcc956c6d2ull }, { 0x2A2BF0, 0xD, 0x6e44d9aba9ea4eddull },   // with the bits of its length
    { 0x2B72A0, 0x99, 0xe3b5dc5b71db7d03ull }, { 0x2B7070, 0x96, 0x8cf7ee0a14b273bcull }, { 0x2B6760, 0x266, 0x42a79f9b9e75ea16ull },   // packed integers and numbers
};
constexpr size_t RvaPropertyTypes = 0x4F3860;      // one row of functions per property type
constexpr size_t RvaStatisticsOn = 0x8AA690;       // dtwatch: how many bits each property took

struct BitBuffer   // bf_read and bf_write
{
    uint32_t* words;
    int bytes;
    int bits;
    int at;
    bool overflow;
    bool assertOnOverflow;
    const char* name;
};
static_assert(offsetof(BitBuffer, at) == 0x10 && offsetof(BitBuffer, overflow) == 0x14);

enum PropertyType { Int, Float, Vector, VectorXY, String, Array, DataTable, LuaTable, PropertyTypes };

struct Property   // SendProp
{
    char head[0x10];
    int type;
    int bits;
    char ranges[8];
    const Property* element;   // of an array
    char methods[8];
    int elements;              // the most it can have
    char names[0x20];
    int flags;
};
static_assert(offsetof(Property, element) == 0x20 && offsetof(Property, elements) == 0x30 && offsetof(Property, flags) == 0x54);
constexpr int FlagCoord = 1 << 1, FlagNoScale = 1 << 2, FlagNormal = 1 << 5, FlagVarInt = 1 << 5;   // one bit, by type
constexpr int FlagCoordMultiplayer = 1 << 13, FlagCoordMultiplayerLow = 1 << 14, FlagCoordMultiplayerWhole = 1 << 15;
constexpr int FlagsCoordMultiplayer = FlagCoordMultiplayer | FlagCoordMultiplayerLow | FlagCoordMultiplayerWhole;

struct PropertyFunctions   // PropTypeFns
{
    void* before[6];
    void (*skip)(const Property*, BitBuffer*);
    void* after[2];
};
static_assert(sizeof(PropertyFunctions) == 72);

struct Decoder   // CRecvDecoder
{
    char head[0x58];
    const Property* const* properties;
    char middle[8];
    int count;
};
static_assert(offsetof(Decoder, count) == 0x68);

struct Table   // RecvTable
{
    void* properties;
    int count;
    const Decoder* decoder;
};
static_assert(offsetof(Table, decoder) == 0x10);

using MergeFn = int(const Table*, BitBuffer* oldState, BitBuffer* newState, BitBuffer* out, int objectId, int* changed, bool countStatistics);
inline MergeFn* g_shipped;
inline const PropertyFunctions* g_types;
inline const unsigned char* g_statisticsOn;

constexpr int MaxProperties = 4096;
constexpr uint32_t NoProperty = ~0u;   // before the first one and after the last

// ---------------------------------------------------------------- bits

// 1 to 32 bits. Touches only words that hold some of them.
inline uint32_t ReadBits(const uint32_t* words, int at, int count)
{
    const uint64_t low = words[at >> 5], high = words[(at + count - 1) >> 5];
    return static_cast<uint32_t>((low | high << 32) >> (at & 31)) & (~0u >> (32 - count));
}

constexpr int LookBits = 57;   // that eight bytes from any position hold

// The next LookBits bits; behind `end` they are 0.
inline uint64_t Look(const uint32_t* words, int at, int end)
{
    uint64_t bits = 0;
    if (at + 64 <= end)
    {
        memcpy(&bits, reinterpret_cast<const char*>(words) + (at >> 3), sizeof bits);
        return bits >> (at & 7);
    }
    const int left = (std::min)(end - at, LookBits);
    if (left > 0) bits = ReadBits(words, at, (std::min)(left, 32));
    if (left > 32) bits |= static_cast<uint64_t>(ReadBits(words, at + 32, left - 32)) << 32;
    return bits;
}

// Writes bits one behind the other. The word in progress is kept here: Finish writes it, with the bits behind the end as they are.
class BitWriter
{
public:
    BitWriter(uint32_t* words, int at) : out_(words + (at >> 5)), filled_(at & 31), word_(filled_ ? *out_ & (~0u >> (32 - filled_)) : 0) {}

    // Up to 32 bits; `value` has none above them.
    void Put(uint32_t value, int count)
    {
        word_ |= static_cast<uint64_t>(value) << filled_;
        filled_ += count;
        if (filled_ < 32) return;
        *out_++ = static_cast<uint32_t>(word_);
        word_ >>= 32;
        filled_ -= 32;
    }

    void Copy(const uint32_t* from, int at, int count)
    {
        const uint32_t* in = from + (at >> 5);
        const int shift = at & 31;
        for (; count >= 64; count -= 64, at += 64, in += 2, out_ += 2)
        {
            uint64_t bits;
            memcpy(&bits, in, sizeof bits);
            if (shift) bits = bits >> shift | static_cast<uint64_t>(in[2]) << (64 - shift);
            const uint64_t joined = word_ | bits << filled_;
            memcpy(out_, &joined, sizeof joined);
            word_ = filled_ ? bits >> (64 - filled_) : 0;
        }
        if (count >= 32)
        {
            Put(ReadBits(from, at, 32), 32);
            at += 32;
            count -= 32;
        }
        if (count) Put(ReadBits(from, at, count), count);
    }

    void Finish()
    {
        if (filled_) *out_ = (*out_ & (~0u << filled_)) | static_cast<uint32_t>(word_);
    }

private:
    uint32_t* out_;
    int filled_;      // bits in word_, below 32
    uint64_t word_;
};

// ---------------------------------------------------------------- the streams

// The distance to the next property, less one, in 4, 8 or 12 bits behind a 1 and the size. The writer takes the smallest size.
constexpr int DistanceBits[] = { 4, 8, 12 };
constexpr uint32_t SmallestDistance[] = { 0, 16, 256 };
constexpr int MarkBits = 3;
constexpr int ValueLookBits = LookBits - MarkBits - DistanceBits[2];   // what one look still shows of a value behind any header

// The length of a number, which its first two bits tell when it is packed: whether there is a whole part and a fraction, or
// for the multiplayer forms whether it lies inside the world and has a whole part.
inline int FloatBits(const Property& property, uint64_t start)
{
    static constexpr int Coord[] = { 2, 2 + 1 + 14, 2 + 1 + 5, 2 + 1 + 14 + 5 };
    static constexpr int Multiplayer[] = { 3 + 5, 3 + 5, 3 + 14 + 5, 3 + 11 + 5 };
    static constexpr int MultiplayerLow[] = { 3 + 3, 3 + 3, 3 + 14 + 3, 3 + 11 + 3 };
    static constexpr int MultiplayerWhole[] = { 2, 2, 2 + 1 + 14, 2 + 1 + 11 };
    const int flags = property.flags;
    if (!(flags & (FlagCoord | FlagsCoordMultiplayer))) return flags & FlagNoScale ? 32 : flags & FlagNormal ? 12 : property.bits;
    const auto& lengths = flags & FlagCoord ? Coord : flags & FlagCoordMultiplayer ? Multiplayer : flags & FlagCoordMultiplayerLow ? MultiplayerLow : MultiplayerWhole;
    return lengths[start & 3];
}

// The length of a value that starts with `start`, of which ValueLookBits are known; 0 when that does not tell it.
inline int ValueBits(const Property& property, uint64_t start)
{
    switch (property.type)
    {
    case Int:
    {
        if (!(property.flags & FlagVarInt)) return property.bits;
        constexpr int MostBytes = 5;   // each with 7 bits, and a bit for whether another follows
        constexpr uint64_t LastByte = 0x8080808080ull;
        const uint64_t last = ~start & LastByte;
        return last ? std::countr_zero(last) + 1 : MostBytes * 8;
    }
    case Float: return FloatBits(property, start);
    case Vector:
    {
        int bits = FloatBits(property, start);
        bits += FloatBits(property, start >> (bits & 63));
        if (property.flags & FlagNormal) return bits + 1;
        const bool packed = property.flags & (FlagCoord | FlagsCoordMultiplayer);
        if (packed && bits + 2 > ValueLookBits) return 0;
        return bits + FloatBits(property, start >> (bits & 63));
    }
    case VectorXY:
    {
        const int bits = FloatBits(property, start);
        return bits + FloatBits(property, start >> (bits & 63));
    }
    case String:
    {
        constexpr int LengthBits = 9;
        return LengthBits + static_cast<int>(start & ((1u << LengthBits) - 1)) * 8;
    }
    default: return 0;
    }
}

class PropertyReader
{
public:
    explicit PropertyReader(BitBuffer& buffer) : buffer_(buffer), at_(buffer.at) {}

    // Goes to the next property's value, or behind the end mark. False: an error in the stream.
    bool Next()
    {
        previous_ = property_;
        header_ = at_;
        const uint64_t next = Look(buffer_.words, at_, buffer_.bits);
        if (!(next & 1))
        {
            property_ = NoProperty;
            return Advance(1);
        }
        const uint32_t size = next >> 1 & 3;
        if (size >= std::size(DistanceBits) || !Advance(MarkBits + DistanceBits[size])) return false;
        const uint32_t distance = static_cast<uint32_t>(next >> MarkBits) & (~0u >> (32 - DistanceBits[size]));
        smallestSize_ = distance >= SmallestDistance[size];
        property_ += 1 + distance;
        value_ = at_;
        valueStart_ = next >> (at_ - header_);
        return true;
    }

    // Goes behind the value. False: it does not fit in the buffer, or its type has no value.
    bool Skip(const Property& property)
    {
        const int bits = ValueBits(property, valueStart_);
        return bits > 0 ? Advance(bits) : SkipInSteps(property);
    }

    // Goes on behind the values of the properties that follow, up to index `end`, while their headers have the smallest size
    // and one look at the stream tells where the value ends. Nearly all of a baseline is passed here, so the position stays
    // in a register.
    void SkipFollowing(const Decoder& decoder, uint32_t end)
    {
        const uint32_t* const words = buffer_.words;
        const int lastLook = buffer_.bits - 64;
        const uint32_t stop = (std::min)(end, static_cast<uint32_t>(decoder.count));
        int at = at_;
        uint32_t index = property_;
        while (at <= lastLook)
        {
            const uint64_t next = Look(words, at, buffer_.bits);
            // Mostly it is the very next property. As a branch, the processor goes on without waiting for the distance.
            constexpr uint32_t NextProperty = 1, ShortHeader = 0x7F;
            uint32_t distance = 0;
            int headerBits = MarkBits + DistanceBits[0];
            if ((next & ShortHeader) != NextProperty)
            {
                const uint32_t size = next >> 1 & 3;
                if (!(next & 1) || size >= std::size(DistanceBits)) break;
                distance = static_cast<uint32_t>(next >> MarkBits) & (~0u >> (32 - DistanceBits[size]));
                headerBits = MarkBits + DistanceBits[size];
                if (distance < SmallestDistance[size]) break;
            }
            if (distance >= stop - index - 1) break;
            const Property* const property = decoder.properties[index + 1 + distance];
            const int bits = property ? ValueBits(*property, next >> headerBits) : 0;
            if (bits <= 0 || headerBits + bits > buffer_.bits - at) break;
            at += headerBits + bits;
            index += 1 + distance;
        }
        at_ = at;
        property_ = index;
    }

    // Whether the header would be the same behind property `last`.
    bool HeaderHoldsAfter(uint32_t last) const { return smallestSize_ && previous_ == last; }

    uint32_t Current() const { return property_; }
    const uint32_t* Words() const { return buffer_.words; }
    int Header() const { return header_; }
    int Value() const { return value_; }
    int At() const { return at_; }

private:
    bool Advance(int bits)
    {
        if (bits < 0 || bits > buffer_.bits - at_) return false;
        at_ += bits;
        return true;
    }
    bool SkipInSteps(const Property& property)
    {
        switch (property.type)
        {
        case Vector:   // packed numbers, together longer than one look
            for (int number = 0; number < 3; number++)
                if (!Advance(FloatBits(property, Look(buffer_.words, at_, buffer_.bits)))) return false;
            return true;
        case Array: return SkipArray(property);
        case LuaTable:
            buffer_.at = at_;
            g_types[LuaTable].skip(&property, &buffer_);
            at_ = buffer_.at;
            return !buffer_.overflow;
        default: return false;
        }
    }
    // The number of elements, in as many bits as the most of them needs, then the elements.
    bool SkipArray(const Property& property)
    {
        const int lengthBits = property.elements > 0 ? static_cast<int>(std::bit_width(static_cast<uint32_t>(property.elements))) : 1;
        const int length = at_;
        if (!Advance(lengthBits)) return false;
        const int count = static_cast<int>(ReadBits(buffer_.words, length, lengthBits));
        if (count > property.elements) return false;
        for (int element = 0; element < count; element++)
        {
            valueStart_ = Look(buffer_.words, at_, buffer_.bits);
            if (!Skip(*property.element)) return false;
        }
        return true;
    }

    BitBuffer& buffer_;
    int at_;
    int header_ = 0, value_ = 0;
    uint64_t valueStart_ = 0;
    uint32_t property_ = NoProperty, previous_ = NoProperty;
    bool smallestSize_ = false;
};

class PropertyWriter
{
public:
    explicit PropertyWriter(const BitBuffer& out) : bits_(out.words, out.at), at_(out.at), limit_(out.bits) {}

    // The property `in` has just skipped. False: no room, or a value without bits.
    bool Append(const PropertyReader& in)
    {
        if (in.At() == in.Value()) return false;   // the shipped copy of no bits writes zeros behind the end
        const bool keepHeader = in.HeaderHoldsAfter(last_);
        const int from = keepHeader ? in.Header() : in.Value();
        if (!keepHeader || run_ != in.Words() || runEnd_ != from)
        {
            if (!Flush() || (!keepHeader && !WriteHeader(in.Current()))) return false;
            run_ = in.Words();
            runStart_ = from;
        }
        Extend(in);
        return true;
    }

    // `in` has gone on behind more properties than the one appended last.
    void Extend(const PropertyReader& in)
    {
        runEnd_ = in.At();
        last_ = in.Current();
    }

    // Writes the end mark and all that is left. False: no room.
    bool End()
    {
        if (!Flush() || !Take(1)) return false;
        bits_.Put(0, 1);
        bits_.Finish();
        return true;
    }
    int At() const { return at_; }

private:
    bool Take(int bits)
    {
        if (limit_ - at_ < bits) return false;
        at_ += bits;
        return true;
    }
    bool WriteHeader(uint32_t property)
    {
        const uint32_t distance = property - last_ - 1;
        const int size = distance < SmallestDistance[1] ? 0 : distance < SmallestDistance[2] ? 1 : 2;
        const int bits = MarkBits + DistanceBits[size];
        if (!Take(bits)) return false;
        bits_.Put(distance << MarkBits | size << 1 | 1, bits);
        return true;
    }
    bool Flush()
    {
        const int bits = runEnd_ - runStart_;
        if (!Take(bits)) return false;
        bits_.Copy(run_, runStart_, bits);
        runStart_ = runEnd_;
        return true;
    }

    BitWriter bits_;
    int at_;
    const int limit_;
    const uint32_t* run_ = nullptr;   // the properties not copied yet
    int runStart_ = 0, runEnd_ = 0;
    uint32_t last_ = NoProperty;
};

// ---------------------------------------------------------------- the function

inline const Property* PropertyAt(const Decoder& decoder, uint32_t index)
{
    if (index >= static_cast<uint32_t>(decoder.count)) return nullptr;
    const Property* const property = decoder.properties[index];
    return property && static_cast<uint32_t>(property->type) < PropertyTypes && property->type != DataTable ? property : nullptr;
}

// The number of changed properties, or -1 when the shipped function has to do it.
inline int MergeStreams(const Decoder& decoder, PropertyReader& before, PropertyReader& now, PropertyWriter& merged, int* changed)
{
    if (!before.Next() || !now.Next()) return -1;
    int count = 0;
    for (;;)
    {
        // what the new state does not mention stays
        while (before.Current() < now.Current())
        {
            const Property* const kept = PropertyAt(decoder, before.Current());
            if (!kept || !before.Skip(*kept) || !merged.Append(before)) return -1;
            before.SkipFollowing(decoder, now.Current());
            merged.Extend(before);
            if (!before.Next()) return -1;
        }
        if (now.Current() == NoProperty) return merged.End() ? count : -1;

        const Property* const property = PropertyAt(decoder, now.Current());
        if (!property) return -1;
        if (before.Current() == now.Current() && (!before.Skip(*property) || !before.Next())) return -1;
        if (!now.Skip(*property) || !merged.Append(now)) return -1;
        if (changed) changed[count] = static_cast<int>(now.Current());
        count++;
        if (!now.Next()) return -1;
    }
}

inline int Merge(const Table* table, BitBuffer* oldState, BitBuffer* newState, BitBuffer* out, int objectId, int* changed, bool countStatistics)
{
    const bool usual = table && oldState && newState && out && table->decoder && table->decoder->count <= MaxProperties &&
                       !oldState->overflow && !newState->overflow && !out->overflow && !(countStatistics && *g_statisticsOn);
    if (!usual) return g_shipped(table, oldState, newState, out, objectId, changed, countStatistics);

    const int oldStart = oldState->at, newStart = newState->at;
    PropertyReader before(*oldState), now(*newState);
    PropertyWriter merged(*out);
    const int count = MergeStreams(*table->decoder, before, now, merged, changed);
    if (count < 0)
    {
        // Nothing but bits the shipped function writes again has changed in the output.
        oldState->at = oldStart;
        newState->at = newStart;
        oldState->overflow = newState->overflow = false;
        return g_shipped(table, oldState, newState, out, objectId, changed, countStatistics);
    }
    oldState->at = before.At();
    newState->at = now.At();
    out->at = merged.At();
    return count;
}

inline enginepatch::Detour g_patch;

// What the streams need from the engine. nullptr, or why this is not the known build.
inline const char* Bind(unsigned char* engine)
{
    for (const FunctionSite& site : Inlined)
        if (!enginepatch::MatchesBuild(engine, site)) return "a function it calls differs from the known build";
    g_types = reinterpret_cast<const PropertyFunctions*>(engine + RvaPropertyTypes);
    g_statisticsOn = engine + RvaStatisticsOn;
    constexpr size_t Skips[] = { 0x1A9DF0, 0x1AA0C0, 0x1AA4E0, 0x1AA6F0, 0x1AAB30, 0x1AB440 };   // by PropertyType
    for (size_t type = 0; type < std::size(Skips); type++)
        if (reinterpret_cast<const unsigned char*>(g_types[type].skip) != engine + Skips[type]) return "the property types differ from the known build";
    return nullptr;
}

inline const char* Install(unsigned char* engine)
{
    if (const char* why = Bind(engine)) return why;
    return g_patch.Install(engine, MergeDeltas, MergeDeltasMoved, &Merge, g_shipped);
}
}
