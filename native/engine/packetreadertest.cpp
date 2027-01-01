// Offline test of engine/packetwindow.h, packetreader.h and baselinecopy.h:
//   packetreadertest.exe <path to gthruster64_core.dll>
// The installed engine.dll reads made-up packets with its own CL_ProcessPacketEntities loop, for entities, classes and string
// tables made here. Every packet is read by the shipped code first and then with the rewrites in place: both runs have to make
// the same calls into the client with the same values in the same order, and to leave the same entities, baselines and messages.
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "baselinecopy.h"
#include "packetreader.h"
#include "packets.h"

using deltamerge::BitBuffer;
using deltamerge::Property;
using packetwindow::MaxEntities;

static int g_fail;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static unsigned char* g_dll;
template <class T> static void Poke(size_t rva, T value) { enginepatch::WriteCode(g_dll + rva, &value, sizeof value); }

// ---------------------------------------------------------------- what the reading leaves behind

struct Trace
{
    uint64_t hash = 14695981039346656037ull;
    size_t calls = 0;
    std::string messages;
    void Add(const void* bytes, size_t n)
    {
        for (size_t i = 0; i < n; i++) hash = (hash ^ static_cast<const unsigned char*>(bytes)[i]) * 1099511628211ull;
    }
    template <class T> void Note(T value) { Add(&value, sizeof value); }
};
static Trace* g_trace;             // null while timing
static jmp_buf g_abandoned;

static void Say(const char* format, va_list values)
{
    char text[600];
    vsnprintf(text, sizeof text, format, values);
    if (g_trace) g_trace->messages += text;
}
static void Warn(const char* format, ...)
{
    va_list values;
    va_start(values, format);
    Say(format, values);
    va_end(values);
}
// The engine's Error and Host_Error do not come back. As Host_Error does, this leaves by a longjmp that unwinds.
static void GiveUp(const char* format, ...)
{
    va_list values;
    va_start(values, format);
    Say(format, values);
    va_end(values);
    longjmp(g_abandoned, 1);
}
static void NoStamp(const char*, ...) {}
static int g_fullUpdates;   // packets in which the engine dropped all baselines because a change came for an unknown entity
static void WarnOfFullUpdate(const char*, ...)
{
    g_fullUpdates++;
    if (g_trace) g_trace->messages += "full update;";
}

// ---------------------------------------------------------------- classes

constexpr size_t EntityBytes = 0x2000;
constexpr int StructuresPerClass = 6;

struct Receiver   // RecvProp
{
    alignas(8) char bytes[0x60] = {};
    template <class T> void Set(size_t at, T value) { memcpy(bytes + at, &value, sizeof value); }
};
struct Node   // CSendNode
{
    Node** children;
    char unknown[8];
    int childCount;
    char more[0xC];
    short structure;      // the data table property that leads here
    char rest[0x12 + 2];
    unsigned short place;
};
static_assert(offsetof(Node, childCount) == 0x10 && offsetof(Node, structure) == 0x20 && offsetof(Node, place) == 0x36);

static void StoreProxy(const packetreader::PropertyDecode* value, char* structure, char* target);
static void LengthProxy(char* structure, int entity, int count)
{
    if (g_trace) g_trace->Note(count), g_trace->Note(entity), g_trace->Note(structure != nullptr), g_trace->calls++;
}
static int g_hiddenStructure = -1;   // a table whose proxy answers that the client has no such part
static void StructureProxy(const Receiver* property, void** out, char* target, int entity)
{
    const int structure = enginepatch::At<int>(property, 0x58);
    if (g_trace) g_trace->Note(structure), g_trace->Note(entity), g_trace->calls++;
    *out = structure == g_hiddenStructure ? nullptr : target;
}

struct Class
{
    std::vector<std::unique_ptr<Property>> properties;
    std::vector<std::unique_ptr<Receiver>> receivers;
    std::vector<const Property*> list;
    std::vector<const Receiver*> receiverList;
    std::vector<uint8_t> structureOf;
    Node root = {}, nodes[StructuresPerClass] = {};
    Node* children[StructuresPerClass] = {};
    Receiver structures[StructuresPerClass];
    const Receiver* structureList[StructuresPerClass] = {};
    alignas(8) char decoder[0x300] = {};
    deltamerge::Table table = {};
    const char* tableName = "DT_Test";
    alignas(8) char clientClass[0x30] = {};

    template <class T> void Decoder(size_t at, T value) { memcpy(decoder + at, &value, sizeof value); }
};

static Property RandomProperty(std::mt19937& random)
{
    using namespace deltamerge;
    Property property = {};
    static constexpr int Types[] = { Int, Int, Int, Int, Float, Float, Vector, VectorXY, String };
    property.type = Types[random() % std::size(Types)];
    property.bits = 1 + int(random() % 32);
    static constexpr int Flags[] = { 0, 0, FlagCoord, FlagNoScale, FlagNormal, FlagCoordMultiplayer, FlagCoordMultiplayerLow, FlagCoordMultiplayerWhole };
    property.flags = property.type == Int ? (random() % 6 == 0 ? FlagVarInt | int(random() % 2) : int(random() % 2)) : Flags[random() % std::size(Flags)];
    const float low = float(int(random() % 2000)) - 1000, high = low + float(random() % 500);
    memcpy(reinterpret_cast<char*>(&property) + 0x18, &low, sizeof low);
    memcpy(reinterpret_cast<char*>(&property) + 0x1C, &high, sizeof high);
    const char* const name = "m_test";
    memcpy(reinterpret_cast<char*>(&property) + 0x48, &name, sizeof name);
    return property;
}

static void* CreateFor(int entity, int serial);

static std::unique_ptr<Class> MakeClass(std::mt19937& random, int count, bool plain)
{
    auto made = std::make_unique<Class>();
    const auto receiverFor = [&](int type, int offset) {
        auto receiver = std::make_unique<Receiver>();
        receiver->Set(0x00, made->tableName);
        receiver->Set(0x08, type);
        receiver->Set(packetreader::ReceiverProxy, &StoreProxy);
        receiver->Set(packetreader::ReceiverOffset, offset);
        made->receivers.push_back(std::move(receiver));
        return made->receivers.back().get();
    };
    int offset = 0;
    for (int i = 0; i < count; i++)
    {
        made->properties.push_back(std::make_unique<Property>(RandomProperty(random)));
        Property* const property = made->properties.back().get();
        offset = int(random() % ((EntityBytes - 0x900) / 16)) * 16;   // in the structure
        Receiver* receiver = receiverFor(property->type, offset);
        if (random() % 25 == 0)
        {
            made->properties.push_back(std::make_unique<Property>(RandomProperty(random)));
            property->type = deltamerge::Array;
            property->element = made->properties.back().get();
            property->elements = 1 + int(random() % 12);
            receiver->Set(0x20, static_cast<const Receiver*>(receiverFor(property->element->type, 0)));
            receiver->Set(0x28, &LengthProxy);
            receiver->Set(0x4C, 16);
            receiver->Set(0x50, property->elements);
        }
        else if (random() % 30 == 0)
        {
            property->type = deltamerge::LuaTable;
            receiver->Set(packetreader::ReceiverOffset, int(EntityBytes - 0x100 - 0x400));   // stays null: the engine only passes the table then
        }
        made->list.push_back(property);
        made->receiverList.push_back(!plain && random() % 40 == 0 ? nullptr : receiver);
        made->structureOf.push_back(property->type == deltamerge::LuaTable ? uint8_t(0) : uint8_t(random() % (StructuresPerClass + 1)));
    }
    for (int i = 0; i < StructuresPerClass; i++)
    {
        made->nodes[i].structure = short(i);
        made->nodes[i].place = uint16_t(i + 1);
        made->children[i] = &made->nodes[i];
        made->structures[i].Set(0x38, &StructureProxy);
        made->structures[i].Set(0x48, i * 0x80);
        made->structures[i].Set(0x58, i);
        made->structureList[i] = &made->structures[i];
    }
    made->root.children = made->children;
    made->root.childCount = StructuresPerClass;
    made->Decoder(0x58, made->list.data());
    made->Decoder(0x68, count);
    made->Decoder(0x48, int(StructuresPerClass + 1));
    made->structureOf.resize(deltamerge::MaxProperties);   // the engine also looks here for a property a damaged stream makes up
    made->Decoder(0x78, made->structureOf.data());
    made->Decoder(0x88, 1);
    memcpy(made->decoder + 0x10 + 0xA8, &made->root, sizeof made->root);
    made->Decoder(0x1D8, made->receiverList.data());
    made->Decoder(0x1E8, int(made->receiverList.size()));
    made->Decoder(0x1F8, static_cast<const Receiver* const*>(made->structureList));
    made->table.decoder = reinterpret_cast<const deltamerge::Decoder*>(made->decoder);
    memcpy(reinterpret_cast<char*>(&made->table) + 0x18, &made->tableName, sizeof made->tableName);
    const auto create = &CreateFor;
    const deltamerge::Table* const table = &made->table;
    memcpy(made->clientClass, &create, sizeof create);
    memcpy(made->clientClass + 0x10, &made->tableName, sizeof made->tableName);
    memcpy(made->clientClass + packetreader::ClientClassTable, &table, sizeof table);
    return made;
}

// ---------------------------------------------------------------- bit streams

struct Stream
{
    std::vector<uint32_t> words;
    int at = 0;
    void Put(uint32_t value, int bits)
    {
        for (int i = 0; i < bits; i++, at++)
        {
            if (size_t(at >> 5) == words.size()) words.push_back(0);
            words[at >> 5] |= (value >> i & 1) << (at & 31);
        }
    }
    void PutRandom(std::mt19937& random, int bits)
    {
        for (; bits > 0; bits -= 32) Put(random(), (std::min)(bits, 32));
    }
};

static void PutNumber(Stream& to, std::mt19937& random, const Property& property)
{
    using namespace deltamerge;
    const uint32_t start = random() & 3;
    const int bits = FloatBits(property, start);
    to.Put(start, (std::min)(bits, 2));
    to.PutRandom(random, bits - 2);
}

static void PutValue(Stream& to, std::mt19937& random, const Property& property)
{
    using namespace deltamerge;
    switch (property.type)
    {
    case Int:
        if (!(property.flags & FlagVarInt)) return to.PutRandom(random, property.bits);
        for (int more = int(random() % 5); more >= 0; more--) to.Put((random() & 0x7F) | (more ? 0x80 : 0), 8);
        return;
    case Float: return PutNumber(to, random, property);
    case Vector:
        PutNumber(to, random, property);
        PutNumber(to, random, property);
        if (property.flags & FlagNormal) to.Put(random(), 1);
        else PutNumber(to, random, property);
        return;
    case VectorXY:
        PutNumber(to, random, property);
        return PutNumber(to, random, property);
    case String:
    {
        const uint32_t length = random() % 20;
        to.Put(length, 9);
        return to.PutRandom(random, int(length) * 8);
    }
    case Array:
    {
        const uint32_t length = random() % (property.elements + 1);
        to.Put(length, int(std::bit_width(uint32_t(property.elements))));
        for (uint32_t i = 0; i < length; i++) PutValue(to, random, *property.element);
        return;
    }
    case LuaTable: return to.Put(0, 13);
    default: return;
    }
}

static void PutProperties(Stream& to, std::mt19937& random, const Class& type, const std::vector<int>& chosen)
{
    int last = -1;
    for (const int index : chosen)
    {
        const uint32_t distance = uint32_t(index - last - 1);
        const int size = distance < 16 ? 0 : distance < 256 ? 1 : 2;
        to.Put(1u | size << 1, 3);
        to.Put(distance, 4 + size * 4);
        PutValue(to, random, *type.list[index]);
        last = index;
    }
    to.Put(0, 1);
}

static std::vector<int> Choose(std::mt19937& random, const Class& type, int percent)
{
    std::vector<int> chosen;
    for (int i = 0; i < int(type.list.size()); i++)
        if (int(random() % 100) < percent) chosen.push_back(i);
    return chosen;
}

// ---------------------------------------------------------------- the client's side

struct Entity
{
    const void* const* slots;          // IClientNetworkable, and its own IClientUnknown
    int index;
    uint32_t handle;
    const Class* type;
    bool present;
    char* memory;
};
static std::vector<Entity> g_entities(MaxEntities);
static std::vector<char> g_entityMemory;
static const Class* g_creating;
// The class of an entity that is created is only known to the class's own create function in the game; here it is set before.
static const Class* g_classOfUpdate[MaxEntities];
static int g_busyTicks;                // how long the client works on an entity that is created or updated, while timing

static void Busy()
{
    if (!g_busyTicks) return;
    LARGE_INTEGER start, now;
    QueryPerformanceCounter(&start);
    do QueryPerformanceCounter(&now);
    while (now.QuadPart - start.QuadPart < g_busyTicks);
}

static void NoteCall(int what, const Entity* entity, int detail = 0)
{
    if (!g_trace) return;
    g_trace->Note(what), g_trace->Note(entity->index), g_trace->Note(detail);
    g_trace->calls++;
}
static void Release(Entity* self) { NoteCall(1, self); self->present = false; }
static void PreUpdate(Entity* self, int type) { NoteCall(3, self, type); Busy(); }
static char* Base(Entity* self) { NoteCall(4, self); return self->memory; }
static void SetDormant(Entity* self) { NoteCall(5, self); }

// Slot 10h is GetClientClass of a networkable and GetRefEHandle of an unknown, so the unknown is an object of its own.
struct UnknownObject { const void* const* slots; Entity* entity; };
static std::vector<UnknownObject> g_unknowns(MaxEntities);
static UnknownObject* UnknownOf(Entity* self) { return &g_unknowns[self->index]; }
static const uint32_t* Handle(UnknownObject* self) { return &self->entity->handle; }
static const char* ClassOf(Entity* self) { return self->type->clientClass; }
static const void* const UnknownSlots[] = { nullptr, nullptr, reinterpret_cast<const void*>(&Handle) };
static const void* const EntitySlots[] = {
    reinterpret_cast<const void*>(&UnknownOf), reinterpret_cast<const void*>(&Release), reinterpret_cast<const void*>(&ClassOf), nullptr, nullptr, nullptr,
    reinterpret_cast<const void*>(&PreUpdate), nullptr, nullptr, nullptr, nullptr, reinterpret_cast<const void*>(&Base), reinterpret_cast<const void*>(&SetDormant) };

static void* CreateEntity(int index, int serial)
{
    Entity& entity = g_entities[index];
    entity.present = true;
    entity.type = g_creating;
    entity.handle = uint32_t(index) | uint32_t(serial) << 14;
    if (g_trace) memset(entity.memory, 0, EntityBytes);
    NoteCall(6, &entity, serial);
    return &entity;
}

static void StoreProxy(const packetreader::PropertyDecode* value, char* structure, char* target)
{
    const int type = enginepatch::At<int>(value->receiver, 0x08);
    const size_t size = type == deltamerge::Vector ? 12 : type == deltamerge::VectorXY ? 8 : 4;
    if (g_trace)
    {
        g_trace->Note(value->entity), g_trace->Note(value->valueType), g_trace->Note(type);
        const Entity& entity = g_entities[value->entity];
        g_trace->Note(structure - entity.memory), g_trace->Note(target - entity.memory);
        if (type == deltamerge::String) g_trace->Add(value->text, strlen(value->text));
        else g_trace->Add(value->numbers, size);
        g_trace->calls++;
    }
    if (type == deltamerge::String) memcpy(target, value->text, (std::min)(strlen(value->text), size_t(12)));
    else memcpy(target, value->numbers, size);
}

static Entity* NetworkableAt(void*, int index)
{
    return uint32_t(index) < uint32_t(MaxEntities) && g_entities[index].present ? &g_entities[index] : nullptr;
}
static const void* const ListSlots[] = { reinterpret_cast<const void*>(&NetworkableAt) };
static const void* const* g_entityList = ListSlots;

// ---------------------------------------------------------------- the engine's side

struct StringEntry { const void* text; uint32_t* words; int bytes; char rest[0x1C]; };
static_assert(sizeof(StringEntry) == 48);

struct StringTable
{
    alignas(8) char bytes[0x70] = {};
    const void* slots[16] = {};
    alignas(8) char dictionary[0x30] = {};
    const void* dictionarySlots[9] = {};
    std::vector<StringEntry> entries;
    std::vector<Stream> states;
};

static std::vector<std::unique_ptr<Class>> g_classes;
struct ServerClass { const char* clientClass; const char* name; const char* table; int baseline; int unknown; };
static_assert(sizeof(ServerClass) == packetreader::ServerClassSize);
static std::vector<ServerClass> g_serverClasses;
static StringTable g_strings;
static char* g_client;   // the engine's client state

static StringTable* FindTable(void*, const char*) { return &g_strings; }
static int FindString(void*, const char* name) { return atoi(name); }
static const void* const ContainerSlots[] = { nullptr, nullptr, nullptr, reinterpret_cast<const void*>(&FindTable) };
static const void* const* g_container = ContainerSlots;

struct ThreadSafeMemory : packets::MemAlloc
{
    Slots table = {};
    ThreadSafeMemory()
    {
        // Filled, so that a field nobody set shows the same in every run.
        table.alloc = [](packets::MemAlloc*, size_t n) { return memset(malloc(n), 0xCD, n); };
        table.free = [](packets::MemAlloc*, void* p) { free(p); };
        slots = &table;
    }
};

static void PrepareEngine()
{
    static ThreadSafeMemory memory;
    static packets::MemAlloc* global = &memory;
    static alignas(8) char variable[0x90] = {};   // a console variable that is 0
    Poke(packets::RvaMemAllocSlot, &global);
    Poke(0x398CD0, &Warn), Poke(0x398CC0, &Warn), Poke(0x398CA0, &Warn), Poke(0x398C50, &Warn);
    Poke(0x398CD8, &WarnOfFullUpdate);
    Poke(0x398CF0, &GiveUp);
    Poke(0x398C30, &NoStamp);
    Poke(0x612C98, static_cast<char*>(variable));
    Poke(0x611D20, &g_entityList);
    unsigned char jump[enginepatch::AbsoluteJumpSize];
    enginepatch::WriteAbsoluteJump(jump, reinterpret_cast<const void*>(&GiveUp));
    enginepatch::WriteCode(g_dll + 0x1C9170, jump, sizeof jump);   // Host_Error
    for (int i = 0; i <= 32; i++) Poke(0xDBCF80 + i * 4, i ? ~0u >> (32 - i) : 0u);
    for (int i = 0; i < 32; i++) Poke(0xDBBE80 + i * 4, 1u << i), Poke(0x49D270 + i * 4, ~0u << i);

    g_client = reinterpret_cast<char*>(g_dll + packetwindow::RvaClientState);
    Poke(packetwindow::RvaClientState, static_cast<const void*>(g_dll + 0x3BD540 - 0xC8));
    Poke(packetwindow::RvaClientState + packetwindow::StringTables, &g_container);

    const void* const tableSlots = g_strings.slots;
    memcpy(g_strings.bytes, &tableSlots, sizeof tableSlots);
    g_strings.slots[packetreader::SlotUserData / 8] = g_dll + packetreader::RvaUserData;
    g_strings.slots[0x60 / 8] = reinterpret_cast<const void*>(&FindString);
    char* const dictionary = g_strings.dictionary;
    memcpy(g_strings.bytes + packetreader::StringDictionary, &dictionary, sizeof dictionary);
    const void* const slots = g_strings.dictionarySlots;
    memcpy(dictionary, &slots, sizeof slots);
    g_strings.dictionarySlots[packetreader::SlotDictionaryEntry / 8] = g_dll + packetreader::RvaDictionaryEntry;

    g_entityMemory.resize(size_t(MaxEntities) * EntityBytes);
    for (int i = 0; i < MaxEntities; i++)
    {
        g_entities[i] = { EntitySlots, i, 0, nullptr, false, g_entityMemory.data() + size_t(i) * EntityBytes };
        g_unknowns[i] = { UnknownSlots, &g_entities[i] };
    }
}

static void SetClasses(std::mt19937& random, int count, bool plain)
{
    g_classes.clear();
    g_serverClasses.clear();
    g_strings.states.clear();
    g_strings.entries.clear();
    std::fill(std::begin(g_classOfUpdate), std::end(g_classOfUpdate), nullptr);
    for (auto& table : packetreader::g_tables) table.store(nullptr);   // the game's tables live as long as client.dll
    for (int i = 0; i < count; i++)
    {
        g_classes.push_back(MakeClass(random, plain ? 180 : 1 + int(random() % 300), plain));
        g_serverClasses.push_back({ g_classes.back()->clientClass, "class", "DT_Test", random() % 2 ? i : packetreader::NoBaseline, 0 });
        Stream state;
        PutProperties(state, random, *g_classes.back(), Choose(random, *g_classes.back(), 45));
        g_strings.states.push_back(std::move(state));
    }
    for (Stream& state : g_strings.states) g_strings.entries.push_back({ nullptr, state.words.data(), int(state.words.size() * 4), {} });
    const char* const entries = reinterpret_cast<const char*>(g_strings.entries.data());
    memcpy(g_strings.dictionary + 0x28, &entries, sizeof entries);
    Poke(packetwindow::RvaClientState + packetwindow::Classes, g_serverClasses.data());
    Poke(packetwindow::RvaClientState + packetwindow::ClassCount, count);
    Poke(packetwindow::RvaClientState + packetwindow::ClassBits, int(std::bit_width(uint32_t(count))));
}

// The entry in a string table begins with its value, 8 bytes behind the start of the list.
static_assert(offsetof(StringEntry, words) == 8);

// ---------------------------------------------------------------- packets

struct Update { int entity; enum { Enter, Leave, Change, Preserve } kind; int serverClass, serial; };
struct Packet
{
    Stream stream;
    std::vector<Update> updates;      // without those the packet does not mention
    std::vector<uint32_t> before = std::vector<uint32_t>(MaxEntities / 32 + 8);   // entities of the frame it builds on
    bool updatesBaselines;
    int baselineSet;
};

struct World   // what packets are made for; the engine's own state follows
{
    struct Known { bool present = false; int serverClass = 0, serial = 0; };
    std::vector<Known> known = std::vector<Known>(MaxEntities);
};

static Packet MakePacket(std::mt19937& random, World& world, int span, int enterPercent, bool updatesBaselines, int set)
{
    Packet packet;
    packet.updatesBaselines = updatesBaselines;
    packet.baselineSet = set;
    Stream& stream = packet.stream;
    stream.PutRandom(random, int(random() % 50));
    const int start = stream.at;
    int last = -1;
    const int classBits = int(std::bit_width(uint32_t(g_classes.size())));
    for (int entity = int(random() % 20); entity < span; entity += 1 + (random() % 30 ? int(random() % 3) : int(random() % 400)))
    {
        World::Known& known = world.known[entity];
        if (known.present) packet.before[entity / 32] |= 1u << entity % 32;
        Update update = { entity, Update::Preserve, 0, 0 };
        const int pick = int(random() % 100);
        if (!known.present || pick < enterPercent)
        {
            if (!known.present && pick >= enterPercent + 30) continue;
            const bool again = known.present || (known.serial && random() % 2);
            update = { entity, Update::Enter, again ? known.serverClass : int(random() % g_classes.size()), again && random() % 4 ? known.serial : 1 + int(random() % 1000) };
            known = { true, update.serverClass, update.serial };
        }
        else if (pick < enterPercent + 10) update.kind = Update::Leave;
        else if (pick < enterPercent + 60) update = { entity, Update::Change, known.serverClass, 0 };
        if (update.kind == Update::Preserve) continue;

        const uint32_t distance = uint32_t(entity - last - 1);
        const int size = distance < 16 ? 0 : distance < 256 ? 1 : distance < 4096 ? 2 : 3;
        static constexpr int DistanceBits[] = { 4, 8, 12, 32 };
        stream.Put(size, 2);
        stream.Put(distance, DistanceBits[size]);
        last = entity;
        const bool remove = update.kind == Update::Leave && random() % 2;
        stream.Put(update.kind == Update::Leave, 1);
        stream.Put(update.kind == Update::Enter || remove, 1);
        if (remove) known.present = false;
        if (update.kind == Update::Enter) stream.Put(update.serverClass, classBits), stream.Put(update.serial, packetreader::SerialBits);
        if (update.kind != Update::Leave)
        {
            const Class& type = *g_classes[update.serverClass];
            PutProperties(stream, random, type, Choose(random, type, random() % 10 ? 6 : 60));
        }
        packet.updates.push_back(update);
    }
    for (int entity = 0; entity < MaxEntities; entity++)
        if (world.known[entity].present && !(packet.before[entity / 32] >> entity % 32 & 1) &&
            std::none_of(packet.updates.begin(), packet.updates.end(), [&](const Update& u) { return u.entity == entity; }))
            packet.before[entity / 32] |= 1u << entity % 32;
    stream.words.resize(stream.words.size() + 4);
    stream.words.push_back(uint32_t(start));
    return packet;
}

struct Frame { void* slots; int lastEntity; int unknown; uint32_t bits[MaxEntities / 32 + 8]; };
static_assert(offsetof(Frame, bits) == 0x10);

// As CL_ProcessPacketEntities does: the calls at their places in it, so that the changes to them count.
static void CallSite(size_t site, auto... arguments)
{
    int32_t rel;
    memcpy(&rel, g_dll + site + 1, sizeof rel);
    reinterpret_cast<void (*)(decltype(arguments)...)>(g_dll + site + 5 + rel)(arguments...);
}

static int g_gaveUp;
static int g_leftRunning;   // packets that were left while a worker could still be at them
static void ReadPacket(const Packet& packet, int bits)
{
    static alignas(16) char updates[0x10100];
    static Frame before, now;
    memset(updates, 0, 0x58);
    memset(updates + 0x10050, 0, 0x20);
    before = { nullptr, MaxEntities - 1, 0, {} };
    now = {};
    std::copy(packet.before.begin(), packet.before.end(), before.bits);
    BitBuffer stream = { const_cast<uint32_t*>(packet.stream.words.data()), (bits + 7) / 8, bits, int(packet.stream.words.back()), false, false, "packet" };
    const auto set = [&](size_t at, auto value) { memcpy(updates + at, &value, sizeof value); };
    set(0x08, true);
    set(0x10, &before), set(0x18, &now), set(0x20, 3), set(0x24, -1), set(0x28, -1), set(0x2C, -1);
    set(packetwindow::HeaderCount, int(packet.updates.size()));
    set(packetwindow::PacketBits, &stream);
    set(packetwindow::BaselineSet, packet.baselineSet);
    set(packetwindow::UpdatesBaselines, packet.updatesBaselines);
#pragma warning(suppress : 4611)   // the engine's frames and ours are unwound; no object here is destroyed
    if (setjmp(g_abandoned))
    {
        g_gaveUp++;
        g_leftRunning += baselinecopy::g_copy.running || baselinecopy::g_copy.workers.pending || packetreader::g_ahead.running.pending;
        return;
    }
    constexpr size_t DeltaTick = 0x1B8;   // -1: a full update has been asked for
    enginepatch::At<int>(g_client, DeltaTick) = 1;
    if (packet.updatesBaselines) CallSite(baselinecopy::CopySetCall, g_client, packet.baselineSet, packet.baselineSet ? 0 : 1);
    CallSite(packetwindow::ReadUpdatesCall, g_client, static_cast<char*>(updates));
    if (g_trace)
    {
        g_trace->Note(stream.at), g_trace->Note(stream.overflow);
        g_trace->Add(now.bits, sizeof now.bits);
        g_trace->Note(now.lastEntity);
        g_trace->Add(updates + 0x58, size_t(enginepatch::At<int>(updates, 0x10058)) * 8);   // the updates to announce
        g_trace->Add(updates + 0x10050, 12);
    }
}

static baselinecopy::PackedEntity** Baselines(int set)
{
    return reinterpret_cast<baselinecopy::PackedEntity**>(g_client + packetwindow::BaselineSets) + size_t(set) * MaxEntities;
}

static void NoteState(Trace& trace)
{
    for (int set = 0; set < 2; set++)
        for (int i = 0; i < MaxEntities; i++)
        {
            const baselinecopy::PackedEntity* const baseline = Baselines(set)[i];
            trace.Note(baseline != nullptr);
            if (!baseline) continue;
            trace.Note(baseline->clientClass), trace.Note(baseline->serverClass), trace.Note(baseline->entity), trace.Note(baseline->references), trace.Note(baseline->bits);
            // The bits behind the end mark are whatever the merge buffer held: read up to it with the class's own properties.
            const auto table = enginepatch::At<const deltamerge::Table*>(baseline->clientClass, packetreader::ClientClassTable);
            BitBuffer state = { static_cast<uint32_t*>(baseline->data), baseline->bits / 8, baseline->bits };
            deltamerge::PropertyReader reader(state);
            while (reader.Next() && reader.Current() != deltamerge::NoProperty)
            {
                const Property* const property = deltamerge::PropertyAt(*table->decoder, reader.Current());
                if (!property || !reader.Skip(*property)) break;
            }
            trace.Add(baseline->data, size_t(reader.At() / 8));
            trace.Note(reader.At() & 7 ? static_cast<const uint8_t*>(baseline->data)[reader.At() / 8] & ((1 << (reader.At() & 7)) - 1) : 0);
        }
    trace.Add(g_entityMemory.data(), g_entityMemory.size() / 8);   // the entities the packets reach
    for (const Entity& entity : g_entities) trace.Note(entity.present), trace.Note(entity.handle);
    trace.Note(enginepatch::At<int>(g_dll, packetreader::RvaDecodedCount));
}

static void ForgetWorld()
{
    for (int set = 0; set < 2; set++)
        for (int i = 0; i < MaxEntities; i++)
            if (auto*& baseline = Baselines(set)[i]) { free(baseline->data); free(baseline); baseline = nullptr; }
    for (Entity& entity : g_entities) entity.present = false, entity.handle = 0;
    memset(g_entityMemory.data(), 0, g_entityMemory.size());
    for (size_t i = 0; i < g_serverClasses.size(); i++) g_serverClasses[i].baseline = i % 3 ? int(i) : packetreader::NoBaseline;
    enginepatch::At<int>(g_dll, packetreader::RvaDecodedCount) = 0;
}

// ---------------------------------------------------------------- the comparison

struct Scenario { std::vector<Packet> packets; std::vector<int> bits; int hidden; };

static void* CreateFor(int index, int serial)
{
    g_creating = g_classOfUpdate[index] ? g_classOfUpdate[index] : g_classes[0].get();
    return CreateEntity(index, serial);
}

static std::vector<Trace> RunScenario(const Scenario& scenario)
{
    std::vector<Trace> traces;
    g_hiddenStructure = scenario.hidden;
    ForgetWorld();
    for (size_t i = 0; i < scenario.packets.size(); i++)
    {
        for (const Update& update : scenario.packets[i].updates)
            if (update.kind == Update::Enter) g_classOfUpdate[update.entity] = g_classes[update.serverClass].get();
        traces.emplace_back();
        g_trace = &traces.back();
        ReadPacket(scenario.packets[i], scenario.bits[i]);
        g_trace = nullptr;
        NoteState(traces.back());
    }
    return traces;
}

static bool g_slowWorker;   // some packets: the worker starts late, so that the game thread is ahead of it

static G64Core SlowCore(const G64Core* core)
{
    static const G64Core* real;
    real = core;
    G64Core slow = *core;
    slow.Submit = [](G64JobFn fn, void* ctx, G64Priority priority, G64Counter* done) {
        if (!g_slowWorker) return real->Submit(fn, ctx, priority, done);
        struct Late { G64JobFn fn; void* ctx; };
        real->Submit([](void* late) {
            std::unique_ptr<Late> job(static_cast<Late*>(late));
            const auto start = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - start < std::chrono::microseconds(150)) YieldProcessor();
            job->fn(job->ctx);
        }, new Late{ fn, ctx }, priority, done);
    };
    return slow;
}

static const char* InstallAll(const G64Core* core)
{
    if (const char* why = baselinecopy::Install(g_dll, core)) return why;
    return packetreader::Install(g_dll, core);
}
static const char* RemoveAll()
{
    const char* const reader = packetreader::Remove();
    const char* const copy = baselinecopy::Remove();
    return reader ? reader : copy;
}

static int g_taken, g_asked;   // results the game thread used, and merges it came to
static int CountMerges(const deltamerge::Table* table, BitBuffer* oldState, BitBuffer* newState, BitBuffer* out, int objectId, int* changed, bool countStatistics)
{
    const int count = packetreader::MergeDeltas(table, oldState, newState, out, objectId, changed, countStatistics);
    g_asked++;
    g_taken += packetreader::g_taken != nullptr;
    return count;
}

static void TestSame(const G64Core* core)
{
    puts("packets read by the engine and with the rewrites");
    std::mt19937 random(21);
    const G64Core slow = SlowCore(core);
    enum Kind { Clean, Damaged, Late, Kinds };
    static constexpr const char* Names[Kinds] = { "clean", "damaged or cut", "read with a late worker" };
    for (int kind = 0; kind < Kinds; kind++)
    {
        int packets = 0, different = 0, messages = 0;
        size_t calls = 0;
        g_taken = g_asked = g_gaveUp = g_fullUpdates = 0;
        for (int round = 0; round < 40; round++)
        {
            SetClasses(random, 3 + int(random() % 12), false);
            World world;
            Scenario scenario;
            scenario.hidden = round % 4 ? -1 : int(random() % StructuresPerClass);
            int set = 0;
            for (int i = 0; i < 8; i++)
            {
                const bool updatesBaselines = i == 0 || random() % 4;
                Packet packet = MakePacket(random, world, 300 + int(random() % 700), i % 3 ? 15 : 70, updatesBaselines, set);
                if (updatesBaselines) set ^= 1;
                int bits = (packet.stream.at + 7 + 32) & ~7;   // more of the message follows
                const bool damage = kind == Damaged && random() % 2;
                if (damage)
                {
                    for (int n = int(random() % 3); n >= 0; n--) packet.stream.words[random() % (packet.stream.at / 32)] ^= 1u << random() % 32;
                    if (random() % 3 == 0) bits = int(packet.stream.words.back()) + int(random() % (packet.stream.at - packet.stream.words.back()));
                }
                scenario.packets.push_back(std::move(packet));
                scenario.bits.push_back(bits);
            }
            const std::vector<Trace> expected = RunScenario(scenario);
            if (const char* why = InstallAll(kind == Late ? &slow : core)) { Check(false, why); return; }
            unsigned char* const mergeStub = packetreader::g_stubs;
            enginepatch::WriteAbsoluteJump(mergeStub, reinterpret_cast<const void*>(&CountMerges));
            g_slowWorker = kind == Late;
            const std::vector<Trace> ours = RunScenario(scenario);
            g_slowWorker = false;
            if (const char* why = RemoveAll()) { Check(false, why); return; }
            for (size_t i = 0; i < ours.size(); i++)
            {
                packets++;
                different += ours[i].hash != expected[i].hash || ours[i].calls != expected[i].calls || ours[i].messages != expected[i].messages;
                calls += expected[i].calls;
                messages += !expected[i].messages.empty();
            }
        }
        char what[240];
        snprintf(what, sizeof what, "%d packets, %s: same calls (%zu), entities, baselines and messages (%d with a message, %d given up; %d of %d merges were ready)",
                 packets, Names[kind], calls, messages, g_gaveUp / 2, g_taken, g_asked);
        Check(!different, what);
        if (kind == Damaged) Check(g_fullUpdates > 0, "baselines were dropped in the middle of a packet");
        Check(kind == Clean ? g_taken > g_asked / 2 : g_taken > 0, "the worker's results are used");
    }
}

// ---------------------------------------------------------------- what it costs

static void EmptyCaches()
{
    static std::vector<char> large(96 << 20);
    for (size_t at = 0; at < large.size(); at += 64) large[at]++;
}

// A burst as on a large server: 585 weapons come back into view in one packet that also moves to the other set of baselines.
static void TimeBurst(const G64Core* core)
{
    puts("one burst: 585 weapons enter in a packet, 2,500 baselines, empty caches");
    std::mt19937 random(5);
    SetClasses(random, 40, true);
    g_hiddenStructure = -1;
    ForgetWorld();
    constexpr int Known = 2500, Entering = 585;
    std::vector<int> serverClass(Known);
    std::vector<std::vector<int>> inBaseline;
    for (const auto& type : g_classes) inBaseline.push_back(Choose(random, *type, 45));
    for (int i = 0; i < Known; i++)
    {
        serverClass[i] = int(random() % g_classes.size());
        const Class& type = *g_classes[serverClass[i]];
        g_classOfUpdate[i] = &type;
        CreateFor(i, 7);
        Stream state;
        PutProperties(state, random, type, inBaseline[serverClass[i]]);
        for (int set = 0; set < 2; set++)
            reinterpret_cast<baselinecopy::SetBaselineFn*>(g_dll + baselinecopy::SetBaseline.rva)(g_client, set, type.clientClass, i, state.words.data(), int(state.words.size() * 4));
    }
    Packet packet;
    packet.updatesBaselines = true;
    packet.baselineSet = 0;
    int last = -1;
    const int classBits = int(std::bit_width(uint32_t(g_classes.size())));
    for (int i = 0; i < Entering; i++)
    {
        const int entity = 200 + i * 3;
        packet.stream.Put(entity - last - 1 < 16 ? 0 : 1, 2);
        packet.stream.Put(entity - last - 1, entity - last - 1 < 16 ? 4 : 8);
        last = entity;
        packet.stream.Put(2, 2);
        packet.stream.Put(serverClass[entity], classBits);
        packet.stream.Put(7, packetreader::SerialBits);
        PutProperties(packet.stream, random, *g_classes[serverClass[entity]], Choose(random, *g_classes[serverClass[entity]], 6));
        packet.updates.push_back({ entity, Update::Enter, serverClass[entity], 7 });
    }
    packet.stream.words.resize(packet.stream.words.size() + 4);
    packet.stream.words.push_back(0);

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    constexpr int BusyMicroseconds = 8;   // the client's own work per entity: updates, proxies and scripts
    g_busyTicks = int(frequency.QuadPart * BusyMicroseconds / 1000000);
    const auto time = [&] {
        EmptyCaches();
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        ReadPacket(packet, packet.stream.at);
        QueryPerformanceCounter(&end);
        return double(end.QuadPart - start.QuadPart) * 1000 / double(frequency.QuadPart) - Entering * BusyMicroseconds / 1000.0;
    };

    // All ways in turn, so that other work on the machine hits them alike.
    enum Way { Shipped, Merged, Copied, Ahead, Ways };
    std::vector<double> runs[Ways];
    const char* why = nullptr;
    for (int round = 0; round < 25 && !why; round++)
        for (int way = 0; way < Ways; way++)
        {
            if (way == Merged) why = deltamerge::Install(g_dll);
            if (way == Copied) why = baselinecopy::Install(g_dll, core);
            if (way == Ahead) why = packetreader::Install(g_dll, core);
            if (why) break;
            runs[way].push_back(time());
            if (way != Ahead) continue;
            why = RemoveAll();
            if (!why) why = deltamerge::g_patch.Remove();
        }
    Check(!why, why ? why : "all rewrites work together and are removed");
    if (why) return;
    double median[Ways];
    for (int way = 0; way < Ways; way++)
    {
        std::sort(runs[way].begin(), runs[way].end());
        median[way] = runs[way][runs[way].size() / 2];
    }
    printf("  INFO  without the client's own work: shipped %.2f ms, with packet_delta_merge %.2f, and baselines by workers %.2f, and read ahead %.2f\n",
           median[Shipped], median[Merged], median[Copied], median[Ahead]);
    g_busyTicks = 0;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { puts("usage: packetreadertest.exe <path to gthruster64_core.dll>"); return 2; }
    const HMODULE coreDll = LoadLibraryW(argv[1]);
    const auto get = coreDll ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(coreDll, "G64CoreGet")) : nullptr;
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
    g_dll = reinterpret_cast<unsigned char*>(LoadLibraryExW(game.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!get || !g_dll) { puts("the core or the game's engine.dll is not there"); return 2; }
    const G64Core* const core = get();

    PrepareEngine();
    std::mt19937 random(1);
    SetClasses(random, 3, true);
    const char* why = InstallAll(core);
    Check(!why, why ? why : "installed over the known build");
    if (why) return 1;
    Check(packetreader::Install(g_dll, core) && baselinecopy::Install(g_dll, core), "not installed twice");
    Check(!RemoveAll(), "removed");
    for (const enginepatch::FunctionSite& site : { packetwindow::ProcessPacket, packetwindow::CopyNewEntity, packetwindow::FreeBaselines, packetwindow::Disconnect })
        Check(enginepatch::MatchesBuild(g_dll, site), "removal restores the function");

    TestSame(core);
    Check(!g_leftRunning, "no worker is left at a packet the engine gave up");
    TimeBurst(core);

    Poke<unsigned char>(0x1AB8E0 + 0x20, 0x90);
    Check(packetreader::Install(g_dll, core) != nullptr, "a changed byte in a function it relies on is refused");
    Check(!packetwindow::g_patch.Installed(), "nothing stays behind after a refusal");
    printf("packetreadertest: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
