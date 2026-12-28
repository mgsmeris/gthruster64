// The client's scratch arrays for poses, kept per thread. client.dll holds them in three lock-free lists that every thread shares:
// matrices for IK (93D140, 3000h bytes), quaternions (93D250, 1000h) and positions (93D260, C00h). Blending two sequences takes and
// returns four of them, each time with a 16-byte interlocked exchange of the list's head, and in a threaded bone pass all threads pull
// at the same cache lines.
//
// 18EF80 takes a block from a list and 18F080 returns one. The rewrite answers for these three lists from a stack of blocks the calling
// thread returned before. An empty or full stack, and any other list, goes to the shipped function: when the shared list is empty too,
// the caller allocates, as ever. The blocks are the game's own, and what is in them means nothing between a return and the next take.
// Nobody reads the two functions' other effects: the lists' depth has no reader, and no caller uses what 18F080 answers.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "detour.h"

namespace posebuffers
{
using enginepatch::FunctionSite;

constexpr FunctionSite TakeBlock = { 0x18EF80, 130, 0xD68FFFA3615DF97Full };
constexpr FunctionSite ReturnBlock = { 0x18F080, 159, 0x6102423900C84AB6ull };
constexpr size_t TakeBlockMoved = 6, ReturnBlockMoved = 5;
// The constructors of the three lists; each names its list's address.
constexpr FunctionSite ListConstructors[] = {
    { 0x28900, 57, 0x76D7703343962428ull }, { 0x28940, 57, 0xF32EB3CA7F918480ull }, { 0x289D0, 57, 0x4D80919CD9C5F418ull },
};
constexpr size_t RvaLists[] = { 0x93D140, 0x93D250, 0x93D260 };
constexpr int Lists = 3;

// One sequence blend holds two blocks of a list, an attachment follow (1955C0) three; deeper nesting reaches the shared list.
constexpr int BlocksPerList = 10;      // with these a ThreadBlocks is four cache lines
// Every thread that ever set up bones: the game thread, the scheduler's and the engine's workers. One more uses the shared lists.
constexpr int MaxThreads = 64;

using TakeFn = void*(void* list);
using ReturnFn = void*(void* list, void* block);

struct alignas(64) ThreadBlocks
{
    int held[Lists];
    void* blocks[Lists][BlocksPerList];
};
static_assert(sizeof(ThreadBlocks) == 256);

inline ThreadBlocks g_threads[MaxThreads];      // not thread_local: a thread that ended leaves its blocks where Remove finds them
inline std::atomic<int> g_threadsSeen;
inline thread_local ThreadBlocks* t_blocks;

inline unsigned char* g_client;
inline TakeFn* g_shippedTake;
inline ReturnFn* g_shippedReturn;
inline enginepatch::Detour g_take, g_return;

// -1 for a list of something else.
inline int ListIndex(const void* list)
{
    const size_t rva = static_cast<size_t>(static_cast<const unsigned char*>(list) - g_client);
    for (int i = 0; i < Lists; i++)
        if (rva == RvaLists[i]) return i;
    return -1;
}

// nullptr when every place is taken.
inline ThreadBlocks* ClaimThreadBlocks()
{
    if (g_threadsSeen.load(std::memory_order_relaxed) >= MaxThreads) return nullptr;
    const int place = g_threadsSeen.fetch_add(1, std::memory_order_relaxed);
    if (place < MaxThreads) t_blocks = &g_threads[place];
    return t_blocks;
}

inline void* Take(void* list)
{
    ThreadBlocks* const own = t_blocks;
    const int index = own ? ListIndex(list) : -1;
    if (index < 0 || !own->held[index]) return g_shippedTake(list);
    return own->blocks[index][--own->held[index]];
}

inline void* Return(void* list, void* block)
{
    const int index = ListIndex(list);
    if (index < 0) return g_shippedReturn(list, block);
    ThreadBlocks* const own = t_blocks ? t_blocks : ClaimThreadBlocks();
    if (!own || own->held[index] == BlocksPerList) return g_shippedReturn(list, block);
    own->blocks[index][own->held[index]++] = block;
    return nullptr;
}

// nullptr when the functions and lists are the known build's, else why not.
inline const char* CheckSites(const unsigned char* client)
{
    if (!enginepatch::MatchesBuild(client, TakeBlock) || !enginepatch::MatchesBuild(client, ReturnBlock))
        return "the lists' functions differ from the known build (or are already rewritten)";
    for (const FunctionSite& constructor : ListConstructors)
        if (!enginepatch::MatchesBuild(client, constructor)) return "a list of pose arrays is not where it was";
    return nullptr;
}

// Game thread, between frames: no thread sets up bones. The blocks the threads hold go back to the game's lists.
inline const char* Remove()
{
    if (!g_client) return nullptr;
    const char* const take = g_take.Remove();
    const char* const giveBack = g_return.Remove();
    for (ThreadBlocks& thread : g_threads)
        for (int i = 0; i < Lists; i++)
            while (thread.held[i]) g_shippedReturn(g_client + RvaLists[i], thread.blocks[i][--thread.held[i]]);
    return take ? take : giveBack;
}

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* client)
{
    if (const char* why = CheckSites(client)) return why;
    g_client = client;
    const char* why = g_return.Install(client, ReturnBlock, ReturnBlockMoved, &Return, g_shippedReturn);
    if (!why) why = g_take.Install(client, TakeBlock, TakeBlockMoved, &Take, g_shippedTake);
    if (why) Remove();
    return why;
}
}
