// Offline test of the scratch arrays of bone setup (engine/posebuffers.h) and the box corners of props (engine/boxcorners.h) against
// the installed client.dll and engine.dll: posebufferstest.exe. Writes nothing to the game folder.
//  1. the pool: blocks come back to the thread that returned them, a full or empty stack and other lists use the shipped functions,
//     Remove hands every block back;
//  2. the installed client.dll blends the four animations of a sequence and solves IK locks (all three lists) for a made-up model:
//     the same pose bit for bit with the rewrite, whatever is in the arrays, on one thread and on eight;
//  3. the installed engine.dll answers with the same corners, and other threads no longer overwrite one that is still in use.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "boxcorners.h"
#include "posebuffers.h"

static int g_fail;
static void Check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }

static const std::wstring Game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";

static double Nanoseconds()
{
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart);
}

// Runs work(thread) on several threads that start together; the time of the slowest.
template <class Work>
static double OnThreads(int count, Work work)
{
    std::atomic<int> ready{ 0 };
    std::atomic<bool> go{ false };
    std::vector<std::thread> threads;
    for (int t = 0; t < count; t++)
        threads.emplace_back([&, t] { ready++; while (!go) std::this_thread::yield(); work(t); });
    while (ready != count) std::this_thread::yield();
    const double start = Nanoseconds();
    go = true;
    for (std::thread& thread : threads) thread.join();
    return Nanoseconds() - start;
}

// ---- the installed client.dll ----------------------------------------------------------------
static unsigned char* g_client;
static void* TakeFrom(int list)
{
    return reinterpret_cast<posebuffers::TakeFn*>(g_client + posebuffers::TakeBlock.rva)(g_client + posebuffers::RvaLists[list]);
}
static void ReturnTo(int list, void* block)
{
    reinterpret_cast<posebuffers::ReturnFn*>(g_client + posebuffers::ReturnBlock.rva)(g_client + posebuffers::RvaLists[list], block);
}

constexpr size_t BlockBytes[posebuffers::Lists] = { 0x3000, 0x1000, 0xC00 };
static void* NewBlock(int list) { return _aligned_malloc(BlockBytes[list], 16); }     // stands in for the game's allocation

static std::set<void*> DrainShared(int list)
{
    std::set<void*> blocks;
    while (void* block = posebuffers::g_shippedTake(g_client + posebuffers::RvaLists[list])) blocks.insert(block);
    return blocks;
}

static void TestPool()
{
    printf("scratch arrays per thread\n");
    for (const enginepatch::FunctionSite& site : { posebuffers::TakeBlock, posebuffers::ReturnBlock, posebuffers::ListConstructors[1] })
    {
        std::vector<unsigned char> image(0x190000);
        for (const enginepatch::FunctionSite& each : { posebuffers::TakeBlock, posebuffers::ReturnBlock, posebuffers::ListConstructors[0],
                                                       posebuffers::ListConstructors[1], posebuffers::ListConstructors[2] })
            memcpy(image.data() + each.rva, g_client + each.rva, each.size);
        const bool accepted = !posebuffers::CheckSites(image.data());
        image[site.rva + site.size - 1] ^= 1;
        Check(accepted && posebuffers::CheckSites(image.data()), "the known build is accepted, a changed last byte refused");
    }

    unsigned char take[16], giveBack[16];
    memcpy(take, g_client + posebuffers::TakeBlock.rva, sizeof take);
    memcpy(giveBack, g_client + posebuffers::ReturnBlock.rva, sizeof giveBack);
    const char* why = posebuffers::Install(g_client);
    Check(!why, why ? why : "installed in the loaded client.dll");
    if (why) return;
    Check(posebuffers::Install(g_client) != nullptr, "a second install is refused");
    for (int list = 0; list < posebuffers::Lists; list++) DrainShared(list);

    bool nested = true, spilled = true;
    for (int list = 0; list < posebuffers::Lists; list++)
    {
        nested &= !TakeFrom(list);
        std::vector<void*> blocks(posebuffers::BlocksPerList + 3);
        for (void*& block : blocks) { block = NewBlock(list); ReturnTo(list, block); }
        spilled &= DrainShared(list) == std::set<void*>(blocks.end() - 3, blocks.end());
        for (int i = posebuffers::BlocksPerList; i-- > 0;) nested &= TakeFrom(list) == blocks[i];
        nested &= !TakeFrom(list);
        for (void* block : blocks) _aligned_free(block);
    }
    Check(nested, "blocks come back last in, first out, and an empty stack asks the shared list");
    Check(spilled, "what does not fit goes to the shared list");

    // a block taken here and returned by another thread belongs to that thread, and is not lost when it ends
    void* const wandering = NewBlock(0);
    ReturnTo(0, wandering);
    Check(TakeFrom(0) == wandering, "taken by this thread");
    std::thread([&] { ReturnTo(0, wandering); }).join();
    Check(!TakeFrom(0) && DrainShared(0).empty(), "returned by another thread it is that thread's");

    alignas(16) uint64_t otherList[2] = {};
    alignas(16) uint64_t node[2] = {};
    reinterpret_cast<posebuffers::ReturnFn*>(g_client + posebuffers::ReturnBlock.rva)(otherList, node);
    Check(reinterpret_cast<void*>(otherList[0]) == node, "any other list is the shipped function's");
    Check(reinterpret_cast<posebuffers::TakeFn*>(g_client + posebuffers::TakeBlock.rva)(otherList) == node && !otherList[0], "in both directions");

    // more threads than there are places
    std::atomic<int> lost{ 0 };
    for (int batch = 0; batch < 10; batch++)
        OnThreads(8, [&](int) { void* own = NewBlock(1); ReturnTo(1, own); void* got = TakeFrom(1); if (!got) lost++; else ReturnTo(1, got); });
    Check(lost == 0 && posebuffers::g_threadsSeen >= posebuffers::MaxThreads, "eighty threads: those without a place use the shared list");

    const char* restored = posebuffers::Remove();
    Check(!restored && !memcmp(take, g_client + posebuffers::TakeBlock.rva, sizeof take) &&
              !memcmp(giveBack, g_client + posebuffers::ReturnBlock.rva, sizeof giveBack), "Remove restores the shipped bytes");
    const std::set<void*> back = DrainShared(1);
    Check(DrainShared(0) == std::set<void*>{ wandering } && back.size() == 80, "and the shared lists have every block again");
    for (void* block : back) _aligned_free(block);
    _aligned_free(wandering);
}

// ---- poses, computed by the installed client.dll ------------------------------------------------
// A model without included files, laid out as studio.h has it: one sequence that blends 2 x 2 animations, two IK chains, two locks.
namespace model
{
constexpr int Bones = 60, Animations = 4, Chains = 2, BoneMask = 0x100;
constexpr int BonesAt = 0x1000, AnimationsAt = 0x5000, SequenceAt = 0x5400, SequenceTablesAt = 0x5600, PoseParametersAt = 0x5800,
              ChainsAt = 0x5900, LinksAt = 0x5A00, LocksAt = 0x5C00, TracksAt = 0x6000;
constexpr int BoneSize = 216, AnimationSize = 100, PoseParameterSize = 20, ChainSize = 16, LinkSize = 28, LockSize = 32, TrackSize = 18;

struct Model
{
    alignas(16) char header[0xC000] = {};
    int boneFlags[Bones], parents[Bones];

    template <class T> void Put(size_t at, T value) { memcpy(header + at, &value, sizeof value); }
    void PutBones();
    void PutSequence();
    void PutIk();
    Model() { PutBones(); PutSequence(); PutIk(); }
};

void Model::PutBones()
{
    Put(0x9C, Bones); Put(0xA0, BonesAt);
    for (int i = 0; i < Bones; i++)
    {
        const int at = BonesAt + BoneSize * i;
        boneFlags[i] = BoneMask;
        parents[i] = i ? i - 1 : -1;
        Put(at + 4, parents[i]);
        Put(at + 0x20, 4.0f + 0.1f * i);        // position, then the rotation
        Put(at + 0x38, 1.0f);
        Put(at + 0xA0, BoneMask);
    }
}

void Model::PutSequence()
{
    Put(0xB4, Animations); Put(0xB8, AnimationsAt);
    Put(0xBC, 1); Put(0xC0, SequenceAt);
    Put(0x12C, 2); Put(0x130, PoseParametersAt);
    for (int i = 0; i < 2; i++) Put(PoseParametersAt + PoseParameterSize * i + 12, 1.0f);      // both from 0 to 1

    const int weights = SequenceTablesAt + 2 * Animations;
    Put(SequenceAt + 0x38, Animations); Put(SequenceAt + 0x3C, SequenceTablesAt - SequenceAt);
    for (int i = 0; i < 2; i++)
    {
        Put(SequenceAt + 0x44 + 4 * i, 2);
        Put(SequenceAt + 0x4C + 4 * i, i);
        Put(SequenceAt + 0x5C + 4 * i, 1.0f);
    }
    Put(SequenceAt + 0x9C, weights - SequenceAt);
    for (int i = 0; i < Bones; i++) Put(weights + 4 * i, 1.0f);

    for (int a = 0; a < Animations; a++)
    {
        Put(SequenceTablesAt + 2 * a, static_cast<short>(a));
        const int at = AnimationsAt + AnimationSize * a, tracks = TracksAt + 0x600 * a;
        Put(at + 8, 30.0f); Put(at + 0x10, 1); Put(at + 0x38, tracks - at);
        for (int i = 0; i < Bones; i++)     // a constant rotation (Quaternion64) and position (Vector48) for every bone
        {
            constexpr unsigned char ConstantPosition = 0x01, ConstantRotation = 0x20;
            const int track = tracks + TrackSize * i;
            header[track] = static_cast<char>(i);
            header[track + 1] = static_cast<char>(ConstantPosition | ConstantRotation);
            Put(track + 2, static_cast<short>(i + 1 < Bones ? TrackSize : 0));
            const uint64_t middle = 1u << 20, x = middle + 9000u * (a + 1) * (i % 7), y = middle + 7000u * (a * i % 11), z = middle - 5000u * ((a + i) % 13);
            Put(track + 4, x | y << 21 | z << 42);
            for (int axis = 0; axis < 3; axis++) Put(track + 12 + 2 * axis, static_cast<uint16_t>(0x4000 + 37 * a + 11 * i + 5 * axis));     // 2 and more
        }
    }
}

void Model::PutIk()
{
    Put(0x11C, Chains); Put(0x120, ChainsAt);
    Put(0x140, Chains); Put(0x144, LocksAt);
    for (int c = 0; c < Chains; c++)
    {
        const int chain = ChainsAt + ChainSize * c, links = LinksAt + 3 * LinkSize * c;
        Put(chain + 8, 3); Put(chain + 12, links - chain);
        for (int k = 0; k < 3; k++) Put(links + LinkSize * k, 10 + 20 * c + 4 * k);
        Put(links + 4, 1.0f);                   // knee direction
        Put(LocksAt + LockSize * c, c);
        Put(LocksAt + LockSize * c + 4, 0.75f); // weights of the position and the rotation
        Put(LocksAt + LockSize * c + 8, 0.5f);
    }
}

struct Pose { float positions[256][3], rotations[256][4]; };

// What one thread needs of its own: the CStudioHdr (the blend counts into it) and the CIKContext.
class Animator
{
public:
    explicit Animator(Model& model)
    {
        Point(studio_, 0x00, model.header);
        Point(studio_, 0x50, model.boneFlags);
        Point(studio_, 0x70, model.parents);
        Point(context_, 0x10F0, studio_);
        memcpy(context_ + 0x1178, &BoneMask, sizeof BoneMask);
        const float one = 1.0f;
        for (int i = 0; i < 3; i++) memcpy(context_ + 0x1138 + 20 * i, &one, sizeof one);      // root transform: identity
    }
    void Compute(Pose& pose, int variant)
    {
        using CalcPoseSingleFn = bool(const char* studio, float (*positions)[3], float (*rotations)[4], char* sequence, int index, float cycle,
                                      const float* poseParameters, int boneMask, double time);
        using CalcAutoplayFn = void(void* setup, float (*positions)[3], float (*rotations)[4], float time, char* context);
        float parameters[24] = {};
        parameters[0] = 0.1f + 0.05f * static_cast<float>(variant % 16);
        parameters[1] = 0.9f - 0.07f * static_cast<float>(variant % 11);
        memset(&pose, 0, sizeof pose);
        reinterpret_cast<CalcPoseSingleFn*>(g_client + 0x189A50)(studio_, pose.positions, pose.rotations, Header() + SequenceAt, 0, 0.0f, parameters, BoneMask, 0.0);
        const int noLocks = 0;
        memcpy(context_ + 0x1128, &noLocks, sizeof noLocks);
        void* setup[4] = { studio_ };
        reinterpret_cast<CalcAutoplayFn*>(g_client + 0x187AE0)(setup, pose.positions, pose.rotations, 1.0f, context_);
    }

private:
    char* Header() const { char* header; memcpy(&header, studio_, sizeof header); return header; }
    static void Point(char* object, size_t at, void* target) { memcpy(object + at, &target, sizeof target); }
    alignas(16) char studio_[0x200] = {};
    alignas(16) char context_[0x1200] = {};
};
}   // namespace model

// The next blocks this thread takes hold nothing but NaN.
static void SpoilOwnBlocks()
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (int list = 0; list < posebuffers::Lists; list++)
    {
        void* blocks[posebuffers::BlocksPerList];
        for (void*& block : blocks)
        {
            block = TakeFrom(list);
            if (!block) block = NewBlock(list);
            std::fill_n(static_cast<float*>(block), BlockBytes[list] / sizeof(float), nan);
        }
        for (void* block : blocks) ReturnTo(list, block);
    }
}

static int NoAutoplaySequences(void*, int, unsigned short** list) { *list = nullptr; return 0; }

static void TestPoses()
{
    printf("poses of the installed client.dll\n");
    constexpr size_t RvaModelCache = 0x954648, SlotAutoplayList = 0x120 / 8;
    static void* cacheTable[64];
    static void* cache[1] = { cacheTable };
    cacheTable[SlotAutoplayList] = reinterpret_cast<void*>(&NoAutoplaySequences);
    void** const cacheAt = reinterpret_cast<void**>(g_client + RvaModelCache);
    void* const savedCache = *cacheAt;
    *cacheAt = cache;

    constexpr int Variants = 176, Rounds = 40;     // 16 x 11 blend weights
    const auto model = std::make_unique<model::Model>();
    const auto expected = std::make_unique<model::Pose[]>(Variants);
    {
        model::Animator animator(*model);
        for (int v = 0; v < Variants; v++) animator.Compute(expected[v], v);
    }
    int distinct = 0;
    bool finite = true;
    for (int v = 0; v < Variants; v++)
    {
        distinct += !v || memcmp(&expected[v], &expected[v - 1], sizeof expected[v]) != 0;
        for (int b = 0; b < model::Bones; b++)
            for (float f : expected[v].rotations[b]) finite &= std::isfinite(f);
    }
    Check(distinct == Variants && finite, "the shipped code blends the made-up model, each variant to another pose");

    // the time of one pose, with every pose compared
    const auto run = [&](int threads, bool spoil) {
        std::atomic<int> wrong{ 0 };
        const double time = OnThreads(threads, [&](int t) {
            const auto animator = std::make_unique<model::Animator>(*model);
            const auto pose = std::make_unique<model::Pose>();
            for (int i = 0; i < Rounds * Variants; i++)
            {
                if (spoil) SpoilOwnBlocks();
                const int variant = (i + 31 * t) % Variants;
                animator->Compute(*pose, variant);
                if (memcmp(pose.get(), &expected[variant], sizeof *pose)) wrong++;
            }
        });
        return std::pair(wrong.load(), time / (Rounds * Variants));
    };
    const auto shippedOne = run(1, false), shippedFour = run(4, false);
    Check(!shippedOne.first && !shippedFour.first, "the shipped lists: the same on four threads");

    const char* why = posebuffers::Install(g_client);
    Check(!why, why ? why : "rewrite installed");
    if (why) { *cacheAt = savedCache; return; }
    posebuffers::g_threadsSeen = 0;             // the pool test used up the places; their blocks went back
    const auto ownOne = run(1, false), ownFour = run(4, false);
    Check(!ownOne.first && !ownFour.first, "own arrays: bit for bit the same, on one thread and on four");
    Check(!run(1, true).first && !run(8, true).first, "and with arrays full of NaN, on one thread and on eight");
    Check(posebuffers::g_threads[0].held[0] && posebuffers::g_threads[0].held[1] && posebuffers::g_threads[0].held[2], "all three lists were used");
    printf("  pose and IK, one thread %.0f to %.0f ns, four threads %.0f to %.0f ns each\n", shippedOne.second, ownOne.second, shippedFour.second, ownFour.second);
    Check(!posebuffers::Remove(), "removed");
    *cacheAt = savedCache;
}

// Four arrays taken and returned, as one sequence blend does.
static double BlendCost(int threads)
{
    constexpr int Blends = 400000;
    return OnThreads(threads, [](int) {
        for (int i = 0; i < Blends; i++)
        {
            void* blocks[4];
            for (int b = 0; b < 4; b++)
            {
                blocks[b] = TakeFrom(1 + (b & 1));
                if (!blocks[b]) blocks[b] = NewBlock(1 + (b & 1));
            }
            for (int b = 0; b < 4; b++) ReturnTo(1 + (b & 1), blocks[b]);
        }
    }) / Blends;
}

static void MeasurePool()
{
    const double shippedOne = BlendCost(1), shippedFour = BlendCost(4);
    if (posebuffers::Install(g_client)) return;
    const double ownOne = BlendCost(1), ownFour = BlendCost(4);
    posebuffers::Remove();
    printf("  four arrays taken and returned: one thread %.0f to %.1f ns, four threads %.0f to %.1f ns each\n", shippedOne, ownOne, shippedFour, ownFour);
}

// ---- the installed engine.dll -------------------------------------------------------------------
namespace prop
{
constexpr size_t SlotOrigin = 0x50 / 8, SlotSolid = 0x68 / 8;
constexpr size_t ModelAt = 0x20, MinsAt = 0xBC, MaxsAt = 0xC8, ScaleAt = 0xE0, ModelMinsAt = 0x40;
struct StaticProp
{
    void** table;
    char fields[0x100 - sizeof(void*)];
};
static float g_origin[3];
static int g_solid;
static const float* Origin(void*) { return g_origin; }
static int Solid(void*) { return g_solid; }
}

static void TestCorners()
{
    printf("box corners of static props\n");
    auto* const engine = reinterpret_cast<unsigned char*>(LoadLibraryW((Game + L"bin\\win64\\engine.dll").c_str()));
    Check(engine != nullptr, "engine.dll loads");
    if (!engine) return;
    using CornerFn = const float*(void* collideable);
    CornerFn* const corners[] = { reinterpret_cast<CornerFn*>(engine + boxcorners::Corners[0].rva), reinterpret_cast<CornerFn*>(engine + boxcorners::Corners[1].rva) };

    static void* table[32];
    table[prop::SlotOrigin] = reinterpret_cast<void*>(&prop::Origin);
    table[prop::SlotSolid] = reinterpret_cast<void*>(&prop::Solid);
    alignas(16) prop::StaticProp prop = { table, {} };
    alignas(16) float modelBounds[32] = {};
    char* const object = reinterpret_cast<char*>(&prop);
    const void* const modelAt = modelBounds;
    memcpy(object + prop::ModelAt, &modelAt, sizeof modelAt);

    // both ways a corner is computed: from the box in the world, and from the model's bounds
    const auto answers = [&] {
        std::vector<float> all;
        uint32_t seed = 1;
        const auto next = [&] { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 1024.0f - 8192.0f; };
        for (int i = 0; i < 20000; i++)
        {
            prop::g_solid = i & 1 ? 6 : 2;
            for (float& f : prop::g_origin) f = next();
            for (float& f : modelBounds) f = next();
            for (size_t at = prop::MinsAt; at <= prop::ScaleAt; at += sizeof(float)) { const float f = next(); memcpy(object + at, &f, sizeof f); }
            for (CornerFn* corner : corners) { const float* v = corner(&prop); all.insert(all.end(), v, v + 3); }
        }
        return all;
    };
    const auto survivesOthers = [&] {
        const float* const held = corners[0](&prop);
        const float before = held[0];
        std::thread([&] {
            alignas(16) prop::StaticProp other = prop;
            const float moved = 12345.0f;
            memcpy(reinterpret_cast<char*>(&other) + prop::MaxsAt, &moved, sizeof moved);
            for (uint32_t i = 0; i < boxcorners::RingLength; i++) corners[0](&other);
        }).join();
        return held[0] == before;
    };

    const std::vector<float> shipped = answers();
    prop::g_solid = 2;
    Check(!survivesOthers(), "shipped: 128 questions of another thread overwrite a corner in use");
    unsigned char original[16];
    memcpy(original, engine + boxcorners::NextVector.rva, sizeof original);
    const char* why = boxcorners::Install(engine);
    Check(!why, why ? why : "rewrite installed");
    if (why) return;
    Check(boxcorners::Install(engine) != nullptr, "a second install is refused");
    const std::vector<float> own = answers();
    Check(own.size() == shipped.size() && !memcmp(own.data(), shipped.data(), own.size() * sizeof(float)), "40000 corners, bit for bit the same");
    prop::g_solid = 2;
    Check(survivesOthers(), "a corner in use stays as it is");
    std::set<const float*> live;
    for (uint32_t i = 0; i < boxcorners::RingLength; i++) live.insert(corners[i & 1](&prop));
    Check(live.size() == boxcorners::RingLength, "a thread's last 128 corners are all kept, as before");
    Check(!boxcorners::Remove() && !memcmp(original, engine + boxcorners::NextVector.rva, sizeof original), "Remove restores the shipped bytes");
}

int main()
{
    SetDllDirectoryW((Game + L"bin\\win64").c_str());
    g_client = reinterpret_cast<unsigned char*>(LoadLibraryW((Game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(g_client != nullptr, "client.dll loads");
    if (g_client)
    {
        TestPool();
        TestPoses();
        MeasurePool();
    }
    TestCorners();
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_fail ? 1u : 0u);      // the game's DLLs do not expect to be unloaded here
}
