// Offline test of the entity walk of modelrefresh.h on the entity list and the cast of the installed client.dll: modelrefreshtest.exe
//
// The same entities are walked through the client's FirstBaseEntity and NextBaseEntity and by the nodes of the list. Both have to drop
// the same entities in the same order as a plain search. selftest.exe tests the rest of modelrefresh.h.
#include "modelrefresh.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace
{
using namespace modelrefresh;

int g_fail;
void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

constexpr size_t RvaAnimatingClass = 0x692F78, RvaPlainClass = 0x698620;   // tables of C_BaseAnimating and C_BaseEntity
constexpr size_t SlotHandle = 0x10, ClassSlots = 0x100;
constexpr size_t EntitySize = 0x2400, EntityHandle = 0x100;
constexpr size_t NodeSize = sizeof(EntityNode), FirstNode = 0x08, ListSlots = 0x4000;
constexpr int Models = 80, Includes = 12;

std::vector<void*> g_invalidated;

// A copy of one of the client's classes: its type information stays, two functions are the test's.
class TestClass
{
public:
    TestClass(const unsigned char* client, size_t rva)
    {
        memcpy(slots_, client + rva - sizeof(void*), sizeof slots_);
        slots_[1 + SlotHandle / sizeof(void*)] = reinterpret_cast<void*>(+[](char* self) { return self + EntityHandle; });
        slots_[1 + SlotBaseEntity / sizeof(void*)] = reinterpret_cast<void*>(+[](char* self) { return self; });
    }
    void* const* Table() const { return slots_ + 1; }

private:
    void* slots_[1 + ClassSlots];
};

struct Studio
{
    const void* root;
    const char* virtualModel;
    const void* const* headers;
    char unused[8];
    int headerCount;
};
static_assert(offsetof(Studio, headerCount) == StudioGroupCount);

struct Model
{
    alignas(8) char header[64] = {};
    alignas(8) char virtualModel[0x110] = {};
    std::vector<char> groups = std::vector<char>(Includes * VirtualGroupStride);
};

template <class T> void Put(char* base, size_t offset, T value) { memcpy(base + offset, &value, sizeof value); }

class Scene
{
public:
    Scene(const unsigned char* client, int entities, unsigned seed) : animating_(client, RvaAnimatingClass), plain_(client, RvaPlainClass)
    {
        std::mt19937 random(seed);
        for (int i = 0; i < Models; i++)
        {
            Model& model = *models_.emplace_back(std::make_unique<Model>());
            for (int group = 0; group < Includes; group++) Put<uintptr_t>(model.groups.data(), group * VirtualGroupStride, group ? 1 + random() % Models : i + 1);
            Put(model.virtualModel, VirtualGroups, model.groups.data());
            Put(model.virtualModel, VirtualGroupCount, Includes);
        }
        std::vector<uint32_t> slots(ListSlots);
        for (uint32_t i = 0; i < ListSlots; i++) slots[i] = i;
        std::shuffle(slots.begin(), slots.end(), random);
        char* previous = nullptr;
        for (int i = 0; i < entities; i++)
        {
            char* const node = list_.data() + FirstNode + slots[i] * NodeSize;
            if (previous) Put(previous, offsetof(EntityNode, next), node);
            else Put(list_.data(), ClientWalk.nodesOffset, node);
            previous = node;
            if (random() % 40) Put(node, 0, MakeEntity(random, slots[i]));   // else a slot without an entity
        }
    }

    Walker WalkerOf(const unsigned char* client, bool byNodes)
    {
        Walker walker = Resolve(const_cast<unsigned char*>(client), ClientWalk);
        walker.list = list_.data();
        walker.invalidate = [](void* animating) { g_invalidated.push_back(animating); };
        if (!byNodes) walker.nodesOffset = 0;
        return walker;
    }

    // The entities a plain search finds, in the order of the list.
    std::vector<void*> Holders(uint16_t handle, const void* header) const
    {
        std::vector<void*> holders;
        for (const char* node = Read<const char*>(list_.data(), ClientWalk.nodesOffset); node; node = Read<const char*>(node, offsetof(EntityNode, next)))
        {
            char* const entity = Read<char*>(node, 0);
            if (!entity || Read<void* const*>(entity, 0) != animating_.Table()) continue;
            IncludeSearch includes(handle);
            if (HoldsModel(entity, ClientWalk.handleOffset, ClientWalk.studioOffset, handle, header, includes)) holders.push_back(entity);
        }
        return holders;
    }

    const void* HeaderOf(int model) const { return models_[model]->header; }

private:
    char* MakeEntity(std::mt19937& random, uint32_t slot)
    {
        char* const entity = entities_.emplace_back(std::make_unique<char[]>(EntitySize)).get();
        const bool animates = random() % 5 != 0;
        Put(entity, 0, (animates ? animating_ : plain_).Table());
        Put(entity, EntityHandle, slot | 1u << 14);
        if (!animates) return entity;
        const int model = random() % Models;
        Put(entity, ClientWalk.handleOffset, uint16_t(model + 1));
        if (random() % 8 == 0) return entity;   // has not built its CStudioHdr yet
        std::vector<const void*>& headers = *headers_.emplace_back(std::make_unique<std::vector<const void*>>(Includes));
        for (const void*& header : headers) header = random() % 2 ? HeaderOf(random() % Models) : nullptr;
        Studio& studio = *studios_.emplace_back(std::make_unique<Studio>());
        studio = { HeaderOf(model), random() % 3 ? models_[model]->virtualModel : nullptr, headers.data(), {}, Includes };
        Put(entity, ClientWalk.studioOffset, &studio);
        return entity;
    }

    TestClass animating_, plain_;
    std::vector<char> list_ = std::vector<char>(ClientWalk.nodesOffset + sizeof(void*));
    std::vector<std::unique_ptr<Model>> models_;
    std::vector<std::unique_ptr<char[]>> entities_;
    std::vector<std::unique_ptr<Studio>> studios_;
    std::vector<std::unique_ptr<std::vector<const void*>>> headers_;
};

// Median time of a walk with the processor's caches full of something else, as after the files of a model were read.
double ColdWalkMicroseconds(const Walker& walker)
{
    static std::vector<char> other(64 << 20);
    std::vector<double> times;
    for (int run = 0; run < 41; run++)
    {
        for (size_t i = 0; i < other.size(); i += 64) other[i]++;
        const auto start = std::chrono::steady_clock::now();
        DropHolders(walker, Models + 1, nullptr);
        times.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
    }
    std::nth_element(times.begin(), times.begin() + times.size() / 2, times.end());
    return times[times.size() / 2];
}
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    SetDllDirectoryW((game + L"bin\\win64").c_str());
    auto* const client = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(client && KnownWalk(client, ClientWalk), "client.dll loaded, its walk and entity list are the known build");
    if (g_fail) return 1;

    size_t walks = 0, dropped = 0, different = 0;
    for (unsigned seed = 1; seed <= 20; seed++)
    {
        Scene scene(client, seed == 1 ? 0 : int(seed) * 150, seed);
        const Walker calls = scene.WalkerOf(client, false), nodes = scene.WalkerOf(client, true);
        for (int model = 0; model < Models; model++)
        {
            const uint16_t handle = uint16_t(model + 1);
            const void* const header = model % 2 ? scene.HeaderOf(model) : nullptr;
            const std::vector<void*> expected = scene.Holders(handle, header);
            for (const Walker* walker : { &calls, &nodes })
            {
                g_invalidated.clear();
                DropHolders(*walker, handle, header);
                different += g_invalidated != expected;
                walks++;
                dropped += g_invalidated.size();
            }
        }
    }
    char what[128];
    snprintf(what, sizeof what, "%zu walks drop the %zu entities of the plain search, in its order", walks, dropped);
    Check(!different && dropped, what);

    Scene busy(client, 2600, 99);
    const double calls = ColdWalkMicroseconds(busy.WalkerOf(client, false)), nodes = ColdWalkMicroseconds(busy.WalkerOf(client, true));
    printf("  INFO  a walk over 2,600 entities: %.0f us through the client's functions, %.0f us by the nodes\n", calls, nodes);
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail != 0;
}
