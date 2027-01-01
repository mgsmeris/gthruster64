// The client's leaf system: which entities are in which leaves of the world. Before a frame is drawn, every entity that moved is taken
// out of its leaves and put into those its new box touches (CClientLeafSystem::PreRender, 2138E0).
//
// The entities of a leaf, and the leaves of an entity, are linked lists in two large arrays. Half the time goes into searching the map's
// tree for the boxes, one after the other, and most of the rest is the wait for one link after the other. The rewrite asks for the boxes
// of all moved entities first, in the engine's order, and has the tree searched for them by several threads (boxleaves.h). The lists of
// many entities are followed side by side, only to fetch them into the cache, before the game thread changes them one by one as the
// shipped code does. The lists, their free links included, end up the same.
//
// One thing is earlier than before: the box of an entity is asked for before the entities ahead of it are put into their leaves and
// given the shadows there. That only reads entities and makes model instances, and no box depends on it.
//
// Game thread only.
#pragma once
#include <cstddef>
#include <iterator>
#include <vector>

#include "boxleaves.h"
#include "detour.h"

namespace leafsystem
{
using enginepatch::At;
using enginepatch::FunctionSite;
using enginepatch::Method;

constexpr FunctionSite PreRenderSite = { 0x2138E0, 0x3A6, 0xD460FF2EA6440395ull };
constexpr size_t PreRenderMoved = 10;   // mov rax,rsp; sub rsp,2A8h

// Written out here, or called with what is known of them.
constexpr FunctionSite RemoveLeaves = { 0x214690, 0x19B, 0x60892AF9BC5CBDA5ull };
constexpr FunctionSite RemoveShadows = { 0x214190, 0x19A, 0xE3B05D3C2A3D7FCDull };
constexpr FunctionSite Insert = { 0x212BF0, 0x188, 0xC352734B5F8012C3ull };
constexpr FunctionSite EnumerateLeaf = { 0x212560, 0x6B, 0x44CECC143962861Full };
constexpr FunctionSite AddToLeaf = { 0x20FD90, 0xF6, 0x3072A33FB6E9EE44ull };
constexpr FunctionSite LinkPair = { 0x20FBC0, 0x154, 0xB8EBF1DC680757BAull };
constexpr FunctionSite TakeLeafLink = { 0x2105D0, 0x1DC, 0x137CE2C31C8E3222ull };
constexpr FunctionSite TakeEntityLink = { 0x210BA0, 0x1DC, 0xC472743DAFACB033ull };
constexpr FunctionSite Unlink = { 0x214F90, 0x71, 0xD20284003B8A968Bull };
constexpr FunctionSite AddShadow = { 0x210140, 0xCE, 0xDCB8B415F6D43D5Aull };
constexpr FunctionSite BoundsOf = { 0x2112B0, 0x233, 0x8BE2D44CA19EF52Dull };
constexpr FunctionSite FirstLeafOf = { 0x2126C0, 0x17, 0x8E65BAFF8A3F6B95ull };
constexpr FunctionSite FirstEntityIn = { 0x2126F0, 0x0E, 0x9994CB3F3A78380Eull };

constexpr size_t RvaSystem = 0xA24F60, RvaShadowManager = 0x881F90, RvaEngineClient = 0x954618;
constexpr size_t RvaProfile = 0x63E7D8, RvaExitScope = 0x63E7E0, RvaEnterScope = 0x63E7E8, RvaWarning = 0x63E828;   // imports from tier0.dll
constexpr size_t RvaScopeGroup = 0x6C6C78, RvaScopeName = 0x6C6C88, RvaNeverSettles = 0x6C6CA8;
constexpr size_t ProfileOn = 0x100C;

constexpr size_t SlotLeavesOf = 0xC0;                                       // of the leaf system
constexpr size_t SlotReceivesShadows = 0xB8;                                // of an entity
constexpr size_t SlotRemoveReceiver = 0xD0;                                 // of the shadow manager
constexpr size_t SlotMapTree = 0x150, SlotAreaOf = 0x1C8;                   // of the engine
constexpr size_t SlotEnumerateLeavesInBox = 0x10;                           // of the map's tree
constexpr uint32_t None = 0xFFFFFFFF;
constexpr uint16_t NoShadow = 0xFFFF;

struct LeafInfo
{
    uint32_t firstEntity;
    uint16_t firstShadow;
    uint8_t rest[0x1A];
};
static_assert(sizeof(LeafInfo) == 0x20);

struct EntityInfo   // RenderableInfo_t
{
    enum Flag : uint8_t { AlphaTested = 0x02, StudioModel = 0x04, BrushModel = 0x08, Moved = 0x10, AnyReceiver = AlphaTested | StudioModel | BrushModel };

    char* renderable;
    uint8_t unused[0x10];
    uint32_t firstLeaf;
    uint32_t drawnIn;
    uint8_t flags, group;
    uint16_t firstShadow;
    int16_t area;
    uint8_t rest[0x0A];
};
static_assert(sizeof(EntityInfo) == 0x30 && offsetof(EntityInfo, firstLeaf) == 0x18 && offsetof(EntityInfo, flags) == 0x20 && offsetof(EntityInfo, area) == 0x24);

struct Link
{
    uint32_t owner;      // the entity of a leaf's link, in the low half; the leaf of an entity's link
    uint32_t partner;    // the same pair's link in the other array
    uint32_t previous, next;
};
static_assert(sizeof(Link) == 0x10);

// A CUtlLinkedList of links. A free link, and one that was never put behind another, names itself as its neighbours.
struct LinkArray
{
    Link* links;
    uint32_t allocated;
    int growBy;
    uint32_t head, tail, firstFree;
    int count, taken;
    uint32_t last;
    Link* debug;

    void TakeOut(uint32_t index)
    {
        if (index >= allocated || index > last) return;
        Link& link = links[index];
        if (link.previous == index) return;
        (link.previous == None ? head : links[link.previous].next) = link.next;
        (link.next == None ? tail : links[link.next].previous) = link.previous;
        link.previous = link.next = index;
        count--;
    }
    void Free(uint32_t index)
    {
        TakeOut(index);
        links[index].next = firstFree;
        firstFree = index;
    }
    uint32_t TakeFree()
    {
        const uint32_t index = firstFree;
        Link& link = links[index];
        firstFree = link.next;
        link.previous = link.next = None;
        return index;
    }
    void PutFirst(uint32_t index, uint32_t& first)
    {
        if (first != None)
        {
            TakeOut(index);
            Link& link = links[index];
            Link& follower = links[first];
            link.next = first;
            link.previous = follower.previous;
            follower.previous = index;
            (link.previous == None ? head : links[link.previous].next) = index;
            count++;
        }
        first = index;
    }
};
static_assert(sizeof(LinkArray) == 0x30);

// Which entities are in which leaves, both ways (CBidirectionalSet).
struct Membership
{
    LinkArray ofLeaves, ofEntities;
    uint32_t* (*firstLeafOf)(uint16_t entity);
    uint32_t* (*firstEntityIn)(int leaf);
};

struct ShadowLink
{
    uint16_t shadow, partner, previous, next;
};
struct ShadowInfo
{
    uint32_t unused, checkedFor;
    uint8_t rest[8];
};
static_assert(sizeof(ShadowLink) == 8 && sizeof(ShadowInfo) == 0x10);

// The fields of CClientLeafSystem used here. Every array may move while an entity is called, so none is kept across a call.
struct System
{
    char* self;

    LeafInfo* Leaves() const { return At<LeafInfo*>(self, 0x18); }
    EntityInfo* Entities() const { return At<EntityInfo*>(self, 0x38); }
    ShadowInfo* Shadows() const { return At<ShadowInfo*>(self, 0x68); }
    Membership& Members() const { return At<Membership>(self, 0x98); }
    const ShadowLink* ShadowLinks() const { return At<const ShadowLink*>(self, 0x108); }
    void* ShadowsOfEntities() const { return self + 0x178; }
    uint16_t* Moved() const { return At<uint16_t*>(self, 0x1E8); }
    int& MovedCount() const { return At<int>(self, 0x1F8); }
    uint32_t& CheckNumber() const { return At<uint32_t>(self, 0x22C); }
    bool HasDeferred() const { return At<uint16_t>(self, 0x238) != 0; }
};
constexpr size_t SecondInterface = 8;   // PreRender is called with the address of this part

using PreRenderFn = void(char* second);
using SetFn = void(void* set, uint16_t entity);
using LinkPairFn = void(Membership* members, int leaf, uint16_t entity);
using AddShadowFn = void(char* self, uint16_t entity, uint16_t shadow);
using BoundsFn = void(char* renderable, float* minimum, float* maximum);

inline char* g_client;
inline char* g_engine;
inline const G64Core* g_core;
inline PreRenderFn* g_shippedPreRender;

struct Report
{
    uint64_t frames, moved, leaves, handedBack;   // since the last report; handedBack: frames left to the shipped PreRender
};
inline Report g_report;

template <class Function> Function* InClient(const FunctionSite& site) { return reinterpret_cast<Function*>(g_client + site.rva); }

// ---- fetching -----------------------------------------------------------------------------------------------------

inline void Fetch(const void* address) { _mm_prefetch(static_cast<const char*>(address), _MM_HINT_T0); }
inline void Fetch(const EntityInfo& entity)   // 48 bytes, on one cache line or two
{
    Fetch(static_cast<const void*>(&entity));
    Fetch(static_cast<const void*>(&entity.area));
}

// Hands each item back `Delay` items later, when what was fetched for it has arrived.
template <uint32_t Delay, class Use> class Later
{
public:
    explicit Later(Use use) : use_(use) {}
    ~Later()
    {
        for (uint32_t i = added_ > Delay ? added_ - Delay : 0; i != added_; i++) use_(waiting_[i % Delay]);
    }
    Later(const Later&) = delete;
    Later& operator=(const Later&) = delete;

    void Add(uint32_t item)
    {
        uint32_t& place = waiting_[added_ % Delay];
        if (added_ >= Delay) use_(place);
        place = item;
        added_++;
    }

private:
    Use use_;
    uint32_t added_ = 0;
    uint32_t waiting_[Delay];
};

// Follows many lists side by side. first(i): the first link of list i, or None. visit(link): looks at a link that has arrived.
template <class First, class Visit> void FollowLists(const Link* links, int listCount, First first, Visit visit)
{
    constexpr int SideBySide = 12;
    uint32_t at[SideBySide];
    int active = 0, started = 0;
    const auto start = [&]
    {
        while (started < listCount)
        {
            const uint32_t link = first(started++);
            if (link == None) continue;
            Fetch(links + link);
            at[active++] = link;
            return;
        }
    };
    while (active < SideBySide && started < listCount) start();
    while (active)
        for (int i = active - 1; i >= 0; i--)
        {
            const Link& link = links[at[i]];
            visit(link);
            if (link.next != None)
            {
                Fetch(links + link.next);
                at[i] = link.next;
                continue;
            }
            at[i] = at[--active];
            start();
        }
}

// All that taking entities out of their leaves reads and writes.
inline void FetchMemberships(const System& system, const uint16_t* moved, int count)
{
    constexpr int Ahead = 24;
    const EntityInfo* const entities = system.Entities();
    const LeafInfo* const infos = system.Leaves();
    const Link* const ofLeaves = system.Members().ofLeaves.links;
    for (int i = 0; i < count && i < Ahead; i++) Fetch(entities[moved[i]]);
    const auto fetchNeighbours = [ofLeaves](uint32_t index)
    {
        const Link& link = ofLeaves[index];
        if (link.previous != None) Fetch(ofLeaves + link.previous);
        if (link.next != None) Fetch(ofLeaves + link.next);
    };
    Later<12, decltype(fetchNeighbours)> neighbours(fetchNeighbours);
    FollowLists(
        system.Members().ofEntities.links, count,
        [&](int i)
        {
            if (i + Ahead < count) Fetch(entities[moved[i + Ahead]]);
            const EntityInfo& entity = entities[moved[i]];
            Fetch(static_cast<const void*>(entity.renderable));
            return entity.firstLeaf;
        },
        [&](const Link& link)
        {
            Fetch(ofLeaves + link.partner);
            Fetch(infos + link.owner);
            neighbours.Add(link.partner);
        });
}

// ---- entities that moved ------------------------------------------------------------------------------------------

inline void TakeOutOfLeaves(const System& system, uint16_t moved)
{
    Membership& members = system.Members();
    LeafInfo* const leaves = system.Leaves();
    uint32_t& first = system.Entities()[moved].firstLeaf;
    for (uint32_t index = first; index != None;)
    {
        const Link link = members.ofEntities.links[index];
        uint32_t& firstInLeaf = leaves[link.owner].firstEntity;
        if (firstInLeaf == link.partner) firstInLeaf = members.ofLeaves.links[link.partner].next;
        members.ofLeaves.Free(link.partner);
        members.ofEntities.Free(index);
        index = link.next;
    }
    first = None;
}

inline void PutIntoLeaf(const System& system, int leaf, uint16_t moved)
{
    Membership& members = system.Members();
    if (members.ofLeaves.firstFree == None || members.ofEntities.firstFree == None)
        InClient<LinkPairFn>(LinkPair)(&members, leaf, moved);   // an array has to grow
    else
    {
        const uint32_t inLeaf = members.ofLeaves.TakeFree(), ofEntity = members.ofEntities.TakeFree();
        reinterpret_cast<uint16_t&>(members.ofLeaves.links[inLeaf].owner) = moved;
        members.ofLeaves.links[inLeaf].partner = ofEntity;
        members.ofEntities.links[ofEntity].owner = static_cast<uint32_t>(leaf);
        members.ofEntities.links[ofEntity].partner = inLeaf;
        members.ofLeaves.PutFirst(inLeaf, system.Leaves()[leaf].firstEntity);
        members.ofEntities.PutFirst(ofEntity, system.Entities()[moved].firstLeaf);
    }

    // The shadows that fall on the leaf fall on the entity, each asked for once per entity.
    const EntityInfo& entity = system.Entities()[moved];
    constexpr int FlatAndProjected = 3;
    if (!(entity.flags & EntityInfo::AnyReceiver)) return;
    if (!Method<bool(char*, int)>(entity.renderable, SlotReceivesShadows)(entity.renderable, FlatAndProjected)) return;
    for (uint16_t index = system.Leaves()[leaf].firstShadow; index != NoShadow; index = system.ShadowLinks()[index].next)
    {
        const uint16_t shadow = system.ShadowLinks()[index].shadow;
        if (system.Shadows()[shadow].checkedFor == system.CheckNumber()) continue;
        InClient<AddShadowFn>(AddShadow)(system.self, moved, shadow);
        system.Shadows()[shadow].checkedFor = system.CheckNumber();
    }
}

// One round of PreRender for the entities that have moved so far. Kept between frames for its memory.
class Round
{
public:
    void Run(const System& system)
    {
        // Entities that move while this round asks for boxes are added behind these and get a round of their own.
        const int count = system.MovedCount();
        const uint16_t* const listed = system.Moved();
        entities_.assign(std::make_reverse_iterator(listed + count), std::make_reverse_iterator(listed));

        FetchMemberships(system, entities_.data(), count);
        for (const uint16_t entity : entities_) TakeOut(system, entity);
        AskForBoxes(system);
        answers_.Find(g_core, g_engine, boxes_);
        PutIntoLeaves(system);
        for (const uint16_t entity : entities_) FindArea(system, entity);

        const int added = system.MovedCount() - count;
        if (added > 0) memmove(system.Moved(), system.Moved() + count, static_cast<size_t>(added) * sizeof(uint16_t));
        system.MovedCount() = added;
        g_report.moved += static_cast<uint64_t>(count);
    }

private:
    static void TakeOut(const System& system, uint16_t moved)
    {
        TakeOutOfLeaves(system, moved);
        InClient<SetFn>(RemoveShadows)(system.ShadowsOfEntities(), moved);

        enum Receiver : int { StudioModel = 0, BrushModel = 2 };
        const EntityInfo& entity = system.Entities()[moved];
        if (!(entity.flags & (EntityInfo::StudioModel | EntityInfo::BrushModel))) return;
        char* const shadows = At<char*>(g_client, RvaShadowManager);
        Method<void(char*, char*, int)>(shadows, SlotRemoveReceiver)(shadows, entity.renderable, entity.flags & EntityInfo::StudioModel ? StudioModel : BrushModel);
    }

    void AskForBoxes(const System& system)
    {
        boxes_.resize(entities_.size());
        for (size_t i = 0; i < entities_.size(); i++)
        {
            boxleaves::Box& box = boxes_[i];
            box = {};
            InClient<BoundsFn>(BoundsOf)(system.Entities()[entities_[i]].renderable, box.minimum, box.maximum);
        }
    }

    void PutIntoLeaves(const System& system)
    {
        for (size_t i = 0; i < entities_.size(); i++)
        {
            FetchHeads(system, i);
            system.CheckNumber()++;
            const boxleaves::Answers::Leaves found = answers_.Of(i);
            for (int k = 0; k < found.count; k++) PutIntoLeaf(system, found.first[k], entities_[i]);
            g_report.leaves += static_cast<uint64_t>(found.count);
        }
    }

    // The leaves of an entity further on, and the first links of those of a nearer one, whose leaves have arrived.
    void FetchHeads(const System& system, size_t i) const
    {
        constexpr size_t LeavesAhead = 6, LinksAhead = 3;
        const LeafInfo* const leaves = system.Leaves();
        if (i + LeavesAhead < entities_.size())
        {
            const boxleaves::Answers::Leaves found = answers_.Of(i + LeavesAhead);
            for (int k = 0; k < found.count; k++) Fetch(leaves + found.first[k]);
        }
        if (i + LinksAhead < entities_.size())
        {
            const boxleaves::Answers::Leaves found = answers_.Of(i + LinksAhead);
            for (int k = 0; k < found.count; k++)
                if (const uint32_t first = leaves[found.first[k]].firstEntity; first != None) Fetch(system.Members().ofLeaves.links + first);
        }
    }

    static void FindArea(const System& system, uint16_t moved)
    {
        constexpr int MostLeaves = 128;
        int leaves[MostLeaves];
        system.Entities()[moved].flags &= static_cast<uint8_t>(~EntityInfo::Moved);
        const int count = Method<int(char*, uint16_t, int*)>(system.self, SlotLeavesOf)(system.self, moved, leaves);
        int area = 0;
        if (count != -1)
        {
            char* const engine = At<char*>(g_client, RvaEngineClient);
            area = Method<int(char*, const int*, int)>(engine, SlotAreaOf)(engine, leaves, count);
        }
        system.Entities()[moved].area = static_cast<int16_t>(area);
    }

    std::vector<uint16_t> entities_;   // the last one to move first, as the engine takes them
    std::vector<boxleaves::Box> boxes_;
    boxleaves::Answers answers_;
};

// The game's own search for the leaves of a box is the one written out in boxleaves.h.
inline bool SearchesShippedTree()
{
    char* const engine = At<char*>(g_client, RvaEngineClient);
    const char* const tree = Method<const char*(char*)>(engine, SlotMapTree)(engine);
    return At<const char*>(At<const char*>(tree, 0), SlotEnumerateLeavesInBox) == g_engine + boxleaves::EnumerateLeavesInBox.rva;
}

// CClientLeafSystem::PreRender, with its scope in the game's profiler.
inline void PreRender(char* second)
{
    static Round round;
    const System system{ second - SecondInterface };
    g_report.frames++;
    if (system.MovedCount() && (system.HasDeferred() || !SearchesShippedTree()))
    {
        g_report.handedBack++;
        return g_shippedPreRender(second);
    }

    char* const profile = At<char*>(g_client, RvaProfile);
    const bool profiling = At<int>(profile, ProfileOn) != 0;
    if (profiling)
    {
        constexpr int BudgetFlags = 4;
        At<void (*)(char*, const char*, int, const char*, bool, int)>(g_client, RvaEnterScope)(
            profile, g_client + RvaScopeName, 0, g_client + RvaScopeGroup, false, BudgetFlags);
    }
    constexpr int MostRounds = 10;
    for (int rounds = 0; system.MovedCount(); rounds++)
    {
        if (rounds == MostRounds)
        {
            At<void (*)(const char*, ...)>(g_client, RvaWarning)(g_client + RvaNeverSettles);
            break;
        }
        round.Run(system);
    }
    if (profiling) At<void (*)(char*)>(g_client, RvaExitScope)(profile);
}

// ---- in the client ------------------------------------------------------------------------------------------------

inline enginepatch::Detour g_preRender;

inline bool Installed() { return g_preRender.Installed(); }

// Game thread, between frames.
inline const char* Remove() { return g_preRender.Remove(); }

// Game thread, between frames. nullptr when installed, else why not. `core` may be null or without helpers.
inline const char* Install(unsigned char* client, unsigned char* engine, const G64Core* core)
{
    for (const FunctionSite& site : { PreRenderSite, RemoveLeaves, RemoveShadows, Insert, EnumerateLeaf, AddToLeaf, LinkPair,
                                      TakeLeafLink, TakeEntityLink, Unlink, AddShadow, BoundsOf, FirstLeafOf, FirstEntityIn })
        if (!enginepatch::MatchesBuild(client, site)) return "a function of client.dll differs from the known build (or is already rewritten)";
    for (const FunctionSite& site : { boxleaves::EnumerateLeavesInBox, boxleaves::WalkBox, boxleaves::BoxesMeet })
        if (!enginepatch::MatchesBuild(engine, site)) return "a function of engine.dll differs from the known build";
    g_client = reinterpret_cast<char*>(client);
    g_engine = reinterpret_cast<char*>(engine);
    g_core = core;
    const Membership& members = System{ g_client + RvaSystem }.Members();
    if (reinterpret_cast<char*>(members.firstLeafOf) != g_client + FirstLeafOf.rva || reinterpret_cast<char*>(members.firstEntityIn) != g_client + FirstEntityIn.rva)
        return "the leaf system is not laid out as in the known build";

    return g_preRender.Install(client, PreRenderSite, PreRenderMoved, &PreRender, g_shippedPreRender);
}
}
