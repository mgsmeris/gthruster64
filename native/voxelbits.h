// An occupancy bitmap for the engine's spatial partition (voxel_bitmap).
//
// A CVoxelTree keeps its entities in cells of four sizes (256, 1024, 4096 and 16384 units); each level is a hash of 512 buckets
// with one node per occupied cell. A box or a ray asks for every cell it touches, and nearly all of them are empty: each of those
// walks a whole bucket chain (15 nodes on average on a city map) to find nothing. The bitmap has one bit per cell, so
//   21D370  the box query of one level goes from one occupied cell to the next, in the engine's order: x outermost, then y, then z
//   21DD10  the search for one cell, which the rays, points and debug drawing use, knows an empty cell without a walk
//
// A set bit means "maybe": every cell with a node has its bit set, and a cell outside the bitmap always counts as maybe. The bits
// change where nodes are linked and freed (21E2F0, 21F790), under the tree's own write lock (tree+C0: 21E7B0, 21F9D0); all queries
// hold its read lock, so a reader on any thread sees nodes and bits agree. A callback of a running query may move entities: the
// engine then gives up the read lock for the write, so no bit is remembered across a callback.
//
// The bitmap is filled from the nodes that exist while both trees are locked for writing, so it can go in at any time.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <xmmintrin.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>

#include "engine/patch.h"

namespace voxelbits
{
// engine.dll, Dec 2026 build
inline constexpr enginepatch::FunctionSite Box = { 0x21D370, 0x382, 0x489315D09699B464ull };
inline constexpr enginepatch::FunctionSite Search = { 0x21DD10, 0x80, 0x923EF4CC924420ACull };
inline constexpr enginepatch::FunctionSite Insert = { 0x21E2F0, 0x4B2, 0xAF4831BD8CE1F565ull };
inline constexpr enginepatch::FunctionSite Erase = { 0x21F790, 0x23C, 0xBBBDD2E0E6F8B04Cull };
inline constexpr enginepatch::FunctionSite LockedInsert = { 0x21E7B0, 0x2EA, 0x289913EC9DF08B8Eull };    // the only caller of Insert
inline constexpr enginepatch::FunctionSite LockedErase = { 0x21F9D0, 0xEA, 0x6B78ECDC11736C36ull };      // the only caller of Erase
constexpr size_t LinkNode = 0x21E668;       // mov [r13+rbp*8+10h],rax: rax the new node, ebx its key, r13 the hash
constexpr size_t FreeNode = 0x21F89F;       // mov edx,20h: r9 the unlinked node, r14 the hash's buckets
constexpr size_t Partition = 0x4F5700, Trees[] = { Partition + 0x70, Partition + 0x140 }, TreeTable = 0x3EEF80;

// Imports from tier0.dll
constexpr size_t ThreadLocalGet = 0x398990, LockForWrite = 0x398A38, UnlockWrite = 0x398A30, FatalError = 0x398CF0;
constexpr size_t VisitBitMessage = 0x3CB9D8;

// CVoxelTree
constexpr size_t TreeLevels = 0x10, TreeHashes = 0x18, TreeIndex = 0x70, TreeVisits = 0x74, TreeEntities = 0x78, TreeLock = 0xC0;
constexpr size_t EntityTable = 0x20;        // in what TreeEntities points at
constexpr int LevelCount = 4;

// CVoxelHash
constexpr size_t HashSize = 0x2088, HashBuckets = 0x10, HashNodes = 0x2010, HashTree = 0x2078, HashLevel = 0x2080;
constexpr int BucketCount = 512;

struct Element
{
    uint16_t entity;
    Element *previous, *next;
};
struct Node
{
    uint32_t key;                           // x, y and z of the cell: 11, 11 and 10 bits
    Element* first;
    Node *previous, *next;                  // a ring
};
struct Bucket
{
    Node* head;
    int count;
};
struct Entity
{
    float mins[3], maxs[3];
    void* handle;
    uint16_t lists;
    uint8_t flags;
    uint8_t levels[2];
    uint16_t visit[2];                      // its bit in a query's visit bits, per tree
    void* leaves[2];
    uint16_t before, after;                 // in the engine's list of entities
};
static_assert(sizeof(Node) == 0x20 && offsetof(Node, next) == 0x18 && offsetof(Element, next) == 0x10);
static_assert(sizeof(Entity) == 0x48 && offsetof(Entity, handle) == 0x18 && offsetof(Entity, visit) == 0x26);
constexpr uint8_t EntityHidden = 1;
constexpr uint16_t NoEntity = 0xFFFF;
struct VisitBits
{
    uint16_t count;
    uint32_t* words;
};
struct Enumerator
{
    virtual int EnumElement(void* handle) = 0;
};
constexpr int StopEnumeration = 1;

template <class T> T& At(void* object, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(object) + offset); }

struct Cell
{
    uint32_t x, y, z;
    explicit Cell(uint32_t key) : x(key & 0x7FF), y((key >> 11) & 0x7FF), z(key >> 22) {}
};
inline uint32_t Key(uint32_t x, uint32_t y, uint32_t z) { return x | y << 11 | z << 22; }

// One bit per cell of a level; the cells of a z column follow each other. The map is 32768 units wide, and its far edge itself falls
// into one more cell.
class Level
{
public:
    static constexpr uint32_t CellsOf(int level) { return (128u >> (2 * level)) + 1; }
    static constexpr size_t WordsOf(int level) { return size_t(CellsOf(level)) * CellsOf(level) * ColumnWords(level); }

    void Use(uint64_t* words, int level) { words_ = words; cells_ = CellsOf(level); columnWords_ = ColumnWords(level); set_ = 0; }
    bool Covers(const Cell& c) const { return c.x < cells_ && c.y < cells_ && c.z < cells_; }
    bool MayHold(const Cell& c) const { return !Covers(c) || (Column(c.x, c.y)[c.z / 64] >> (c.z % 64) & 1); }

    void Set(const Cell& c)
    {
        if (MayHold(c)) return;             // set, or not covered
        Column(c.x, c.y)[c.z / 64] |= uint64_t(1) << (c.z % 64);
        ++set_;
    }
    void Clear(const Cell& c)
    {
        if (!Covers(c) || !MayHold(c)) return;
        Column(c.x, c.y)[c.z / 64] &= ~(uint64_t(1) << (c.z % 64));
        --set_;
    }
    void ClearAll()
    {
        if (set_) memset(words_, 0, size_t(cells_) * cells_ * columnWords_ * sizeof *words_);
        set_ = 0;
    }
    // The first set cell of a column from z to last; last + 1 without one. The column and last are covered.
    uint32_t Next(uint32_t x, uint32_t y, uint32_t z, uint32_t last) const
    {
        if (z > last) return z;
        const uint64_t* column = Column(x, y);
        uint64_t word = column[z / 64] >> (z % 64) << (z % 64);
        for (uint32_t i = z / 64;; word = column[++i])
        {
            unsigned long bit;
            if (_BitScanForward64(&bit, word)) return (std::min)(uint32_t(i * 64 + bit), last + 1);
            if (i == last / 64) return last + 1;
        }
    }

private:
    static constexpr uint32_t ColumnWords(int level) { return (CellsOf(level) + 63) / 64; }
    uint64_t* Column(uint32_t x, uint32_t y) const { return words_ + (size_t(x) * cells_ + y) * columnWords_; }

    uint64_t* words_ = nullptr;
    uint32_t cells_ = 0, columnWords_ = 0;
    uint32_t set_ = 0;                      // bits set
};

struct Tree
{
    char* tree = nullptr;
    Level levels[LevelCount];
};
inline Tree g_trees[2];
inline char* g_engine;
inline uint64_t* g_words;                   // of both trees, null while not installed

// Null for a tree the bitmap does not follow.
inline Level* LevelOf(char* hash)
{
    const char* tree = At<const char*>(hash, HashTree);
    for (Tree& t : g_trees)
        if (t.tree == tree) return &t.levels[At<int>(hash, HashLevel)];
    return nullptr;
}

// The engine's hash (21DD10): the bytes of the key, signed shifts.
inline uint32_t BucketOf(uint32_t key)
{
    const int k = static_cast<int>(key);
    int h = (k & 255) * 33 - 22 + (k >> 8 & 255);
    h = h * 33 + (k >> 16 & 255);
    h = h * 33 + (k >> 24 & 255);
    return static_cast<uint32_t>(h >> 16 ^ h) & (BucketCount - 1);
}

// The node of a cell, null without one.
inline Node* Walk(char* buckets, uint32_t key)
{
    Node* const head = reinterpret_cast<Bucket*>(buckets)[BucketOf(key)].head;
    for (Node* node = head; node;)
    {
        if (node->key == key) return node;
        node = node->next == head ? nullptr : node->next;
    }
    return nullptr;
}

// Replaces 21DD10, which says "none" with -1.
inline Node* FindCell(char* buckets, uint32_t key)
{
    Node* const none = reinterpret_cast<Node*>(~uintptr_t(0));
    const Level* level = LevelOf(buckets - HashBuckets);
    if (level && !level->MayHold(Cell(key))) return none;
    Node* node = Walk(buckets, key);
    return node ? node : none;
}

inline void NodeLinked(char* hash, uint32_t key)       // under the write lock, before the hash counts the node
{
    Level* level = LevelOf(hash);
    if (!level) return;
    if (At<int>(hash, HashNodes) == 0) level->ClearAll();   // the first node since the engine emptied the tree for another map
    level->Set(Cell(key));
}
inline void NodeUnlinked(char* hash, uint32_t key)     // under the write lock
{
    if (Level* level = LevelOf(hash)) level->Clear(Cell(key));
}

// The box query of one level.
class BoxQuery
{
public:
    BoxQuery(char* hash, uint32_t lists, const float* mins, const float* maxs, Enumerator* enumerator)
        : tree_(At<char*>(hash, HashTree)), lists_(lists), enumerator_(enumerator), mins_(_mm_setr_ps(mins[0], mins[1], mins[2], 0)),
          maxs_(_mm_setr_ps(maxs[0], maxs[1], maxs[2], 0))
    {
    }

    // False when the enumerator stopped the query. Once: an entity in several cells is taken at the first.
    template <bool Once> bool Run(const Node* node)
    {
        for (const Element* element = node->first; element;)
        {
            const Element* const current = element;
            if constexpr (!Once) element = current->next;   // the engine's own order: here the callback may take the element away
            if (current->entity != NoEntity)
            {
                const Entity& entity = At<Entity*>(At<char*>(tree_, TreeEntities), EntityTable)[current->entity];
                if ((entity.lists & lists_) && !(entity.flags & EntityHidden) && (!Once || FirstVisit(entity)) && Touches(entity) &&
                    enumerator_->EnumElement(entity.handle) == StopEnumeration)
                    return false;
            }
            if constexpr (Once) element = current->next;
        }
        return true;
    }

private:
    bool FirstVisit(const Entity& entity)
    {
        if (!visits_) visits_ = At<VisitBits* (*)(void*)>(g_engine, ThreadLocalGet)(tree_ + TreeVisits);
        const uint16_t bit = entity.visit[At<int>(tree_, TreeIndex)];
        if (bit >= visits_->count) At<void (*)(const char*, ...)>(g_engine, FatalError)(g_engine + VisitBitMessage, bit);
        uint32_t& word = visits_->words[bit / 32];
        const uint32_t mask = 1u << (bit % 32);
        if (word & mask) return false;
        word |= mask;
        return true;
    }
    bool Touches(const Entity& entity) const    // both loads stay inside the entity
    {
        const __m128 reaches = _mm_cmpge_ps(maxs_, _mm_loadu_ps(entity.mins)), starts = _mm_cmpngt_ps(mins_, _mm_loadu_ps(entity.maxs));
        return (_mm_movemask_ps(_mm_and_ps(reaches, starts)) & 7) == 7;
    }

    char* tree_;
    size_t lists_;
    Enumerator* enumerator_;
    VisitBits* visits_ = nullptr;
    __m128 mins_, maxs_;
};

// Replaces 21D370. first and last are the keys of the box's corner cells.
inline bool EnumerateBox(char* hash, uint32_t lists, uint32_t first, uint32_t last, const float* mins, const float* maxs, Enumerator* enumerator)
{
    char* const buckets = hash + HashBuckets;
    const Level* level = LevelOf(hash);
    BoxQuery query(hash, lists, mins, maxs, enumerator);
    const Cell from(first), to(last);
    if (first == last)
    {
        const Node* node = !level || level->MayHold(from) ? Walk(buckets, first) : nullptr;
        return !node || query.Run<false>(node);
    }
    if (level && !(level->Covers(from) && level->Covers(to))) level = nullptr;
    for (uint32_t x = from.x; x <= to.x; ++x)
        for (uint32_t y = from.y; y <= to.y; ++y)
            for (uint32_t z = from.z;; ++z)
            {
                if (level) z = level->Next(x, y, z, to.z);
                if (z > to.z) break;
                if (const Node* node = Walk(buckets, Key(x, y, z)); node && !query.Run<true>(node)) return false;
            }
    return true;
}

// ---- installing

constexpr size_t StubSize = 256;
inline constexpr char Busy[] = "a query is running";    // Hook's answer when it has to be called again later

inline const char* Check(const unsigned char* en)
{
    for (const enginepatch::FunctionSite* f : { &Box, &Search, &Insert, &Erase, &LockedInsert, &LockedErase })
        if (!enginepatch::MatchesBuild(en, *f)) return "the spatial partition differs from the known build (or is already rewritten)";
    for (size_t tree : Trees)
    {
        char* t = reinterpret_cast<char*>(const_cast<unsigned char*>(en)) + tree;
        if (At<const unsigned char*>(t, 0) != en + TreeTable || At<int>(t, TreeLevels) != LevelCount || !At<char*>(t, TreeHashes)) return "the engine's trees are not where they were";
    }
    return nullptr;
}

struct Site
{
    size_t at;
    const enginepatch::FunctionSite* function;
    size_t stub;                            // where its code starts in the memory near the engine
};
inline constexpr Site Sites[] = { { Box.rva, &Box, 0 }, { Search.rva, &Search, 16 }, { LinkNode, &Insert, 32 }, { FreeNode, &Erase, 96 } };
constexpr size_t JumpSize = 5;
inline unsigned char g_original[std::size(Sites)][JumpSize];
inline unsigned char* g_stub;

// Code that calls ours in the middle of an engine function and goes on after the instruction it replaced.
struct Detour
{
    unsigned char arguments[16];            // the call's arguments, from the engine's registers
    size_t argumentsSize;
    unsigned char save[5], restore[5];      // the one volatile register the engine still needs, to and from [rsp+20h]
    const void* call;
};
inline void WriteDetour(unsigned char* stub, unsigned char* site, const Detour& detour)
{
    unsigned char* p = stub;
    const auto put = [&p](const void* bytes, size_t n) { memcpy(p, bytes, n); p += n; };
    put("\x48\x83\xEC\x30", 4);             // sub rsp,30h: both functions keep the stack aligned
    put(detour.save, sizeof detour.save);
    put(detour.arguments, detour.argumentsSize);
    put("\x48\xB8", 2);                     // mov rax,call
    put(&detour.call, 8);
    put("\xFF\xD0", 2);                     // call rax
    put(detour.restore, sizeof detour.restore);
    put("\x48\x83\xC4\x30", 4);             // add rsp,30h
    put(site, JumpSize);                    // the replaced instruction
    const auto back = enginepatch::Rel32(0xE9, p, site + JumpSize);
    put(back.bytes, sizeof back.bytes);
}

// Both trees locked for writing: no thread is inside a query, an insert or an erase. Only the game thread takes one tree's lock while it
// holds the other's (a callback that asks the other tree), and it is here, outside any query.
class TreesLocked
{
public:
    TreesLocked() { for (size_t tree : Trees) At<void (*)(void*)>(g_engine, LockForWrite)(g_engine + tree + TreeLock); }
    ~TreesLocked() { for (size_t tree : Trees) At<void (*)(void*)>(g_engine, UnlockWrite)(g_engine + tree + TreeLock); }
    TreesLocked(const TreesLocked&) = delete;
    TreesLocked& operator=(const TreesLocked&) = delete;
};

// A callback of a query on this very thread is what runs us: the write lock would wait for ourselves. Point queries leave no trace of
// themselves; a callback of theirs that moves an entity would hang the engine's own lock in the same way, so none does more than look.
inline bool InsideQuery()
{
    for (size_t tree : Trees)
        if (At<void* (*)(void*)>(g_engine, ThreadLocalGet)(g_engine + tree + TreeVisits)) return true;
    return false;
}

inline void FillFromNodes()                 // under the write locks
{
    for (Tree& t : g_trees)
        for (int i = 0; i < LevelCount; ++i)
        {
            const auto* buckets = reinterpret_cast<const Bucket*>(At<char*>(t.tree, TreeHashes) + i * HashSize + HashBuckets);
            for (int b = 0; b < BucketCount; ++b)
                for (const Node* node = buckets[b].head; node;)
                {
                    t.levels[i].Set(Cell(node->key));
                    node = node->next == buckets[b].head ? nullptr : node->next;
                }
        }
}

inline const char* RestoreSites()           // under the write locks
{
    const char* why = nullptr;
    for (size_t i = 0; i < std::size(Sites); ++i)
    {
        unsigned char* site = reinterpret_cast<unsigned char*>(g_engine) + Sites[i].at;
        const auto jump = enginepatch::Rel32(0xE9, site, g_stub + Sites[i].stub);
        if (!memcmp(site, g_original[i], JumpSize)) continue;
        const char* failed = enginepatch::RestoreWhy(enginepatch::RestoreCode(site, jump.bytes, g_original[i], JumpSize), "another module has patched the spatial partition");
        if (failed) why = failed;
    }
    return why;
}

// nullptr when installed. After Check; stub: StubSize bytes of executable memory near the engine, kept for good.
inline const char* Hook(unsigned char* en, unsigned char* stub)
{
    g_engine = reinterpret_cast<char*>(en);
    g_stub = stub;
    if (InsideQuery()) return Busy;

    size_t words = 0;
    for (int i = 0; i < LevelCount; ++i) words += Level::WordsOf(i);
    g_words = static_cast<uint64_t*>(VirtualAlloc(nullptr, 2 * words * sizeof *g_words, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!g_words) return "no memory for the bitmap";

    enginepatch::WriteAbsoluteJump(stub + Sites[0].stub, reinterpret_cast<const void*>(&EnumerateBox));
    enginepatch::WriteAbsoluteJump(stub + Sites[1].stub, reinterpret_cast<const void*>(&FindCell));
    WriteDetour(stub + Sites[2].stub, en + LinkNode,
                { { 0x4C, 0x89, 0xE9, 0x89, 0xDA }, 5,                              // mov rcx,r13; mov edx,ebx
                  { 0x48, 0x89, 0x44, 0x24, 0x20 }, { 0x48, 0x8B, 0x44, 0x24, 0x20 }, reinterpret_cast<const void*>(&NodeLinked) });     // rax
    WriteDetour(stub + Sites[3].stub, en + FreeNode,
                { { 0x49, 0x8D, 0x4E, 0xF0, 0x41, 0x8B, 0x11 }, 7,                  // lea rcx,[r14-10h]; mov edx,[r9]
                  { 0x4C, 0x89, 0x4C, 0x24, 0x20 }, { 0x4C, 0x8B, 0x4C, 0x24, 0x20 }, reinterpret_cast<const void*>(&NodeUnlinked) });   // r9

    const char* why = nullptr;
    {
        const TreesLocked locked;
        uint64_t* next = g_words;
        for (size_t t = 0; t < std::size(Trees); ++t)
        {
            g_trees[t].tree = g_engine + Trees[t];
            for (int i = 0; i < LevelCount; ++i) { g_trees[t].levels[i].Use(next, i); next += Level::WordsOf(i); }
        }
        FillFromNodes();
        for (size_t i = 0; i < std::size(Sites); ++i) memcpy(g_original[i], en + Sites[i].at, JumpSize);
        for (const Site& site : Sites)
            if (!enginepatch::WriteCode(en + site.at, enginepatch::Rel32(0xE9, en + site.at, stub + site.stub).bytes, JumpSize)) { why = "could not unprotect the spatial partition"; break; }
        if (why) { RestoreSites(); for (Tree& t : g_trees) t.tree = nullptr; }
    }
    if (why) { VirtualFree(g_words, 0, MEM_RELEASE); g_words = nullptr; }
    return why;
}

// nullptr when the engine's code is back, Busy when it has to be called again later. A site another module has patched since is left alone
// and reported; without its trees our code then does what the engine's did.
inline const char* Unhook()
{
    if (InsideQuery()) return Busy;
    const char* why;
    {
        const TreesLocked locked;
        why = RestoreSites();
        for (Tree& t : g_trees) t.tree = nullptr;
    }
    VirtualFree(g_words, 0, MEM_RELEASE);
    g_words = nullptr;
    return why;
}
}
