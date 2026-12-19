// The pure part of the static prop lighting precache, done on workers while the map loads.
// docs/engine-load.md section 2.4 has the design.
//
// CStaticPropMgr::PrecacheLighting creates one light cache entry per static prop on the game thread, and
// AddStaticLighting (lightcache.h) decides for each entry which of the map's world lights it visits from
// the entry's visibility row. That choice depends on nothing but the row's bytes and the light array, and
// the props of a map sit in a few hundred clusters, so the lists are computed once per distinct row.
//
// Here the map's own lumps give the clusters the props touch (the prop's origin leaf and the leaves the
// game lump lists for it), the rows of those clusters are decompressed on workers, and the visit list
// of every row is selected with lightcache::SelectLights, the function the entry's own walk uses. The
// game thread then finds the list by the bytes of the row it was given: a row nobody prepared, or a light
// array that differs from the lump's, simply finds nothing and the entry selects its lights itself. A hit is
// byte for byte what the entry would have selected, so the lighting state comes out the same.
//
// Nothing here touches the engine: every input is a lump of the BSP file.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>
#include "../lightcache.h"
#include "load.h"

namespace lightprep
{
constexpr int LumpPlanes = 1, LumpVisibility = 4, LumpNodes = 5, LumpLeafs = 10, LumpModels = 14, LumpWorldLights = 15, LumpGame = 35,
              LumpWorldLightsHdr = 54;
constexpr uint32_t GameLumpStaticProps = 0x73707270;   // 'sprp'
constexpr uint32_t PlaneBytes = 20, NodeBytes = 32, ModelBytes = 48, LeafBytesV0 = 56, LeafBytesV1 = 32;

struct Span
{
    const uint8_t* data = nullptr;
    uint32_t size = 0;
};

inline int32_t I32(const uint8_t* p) { int32_t v; memcpy(&v, p, 4); return v; }
inline uint16_t U16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
inline float F32(const uint8_t* p) { float v; memcpy(&v, p, 4); return v; }

// The world's BSP tree and visibility data, read in place from the lumps (version 20 files).
struct BspView
{
    Span planes, nodes, leafs, models, visibility;
    uint32_t leafVersion = 0;

    uint32_t LeafBytes() const { return leafVersion == 0 ? LeafBytesV0 : LeafBytesV1; }
    uint32_t LeafCount() const { return leafs.size / LeafBytes(); }
    bool Valid() const
    {
        return planes.size % PlaneBytes == 0 && nodes.size % NodeBytes == 0 && nodes.size && leafs.size % LeafBytes() == 0 && leafs.size &&
               models.size >= ModelBytes && visibility.size >= 4 && ClusterCount() > 0 && uint64_t(ClusterCount()) * 8 + 4 <= visibility.size;
    }
    int ClusterCount() const { return visibility.size >= 4 ? I32(visibility.data) : 0; }
    uint32_t RowBytes() const { return (static_cast<uint32_t>(ClusterCount()) + 7) >> 3; }

    // The leaf holding `p`, walking the tree of the world model; -1 on damaged data.
    int PointLeaf(const float* p) const
    {
        int node = I32(models.data + 36);
        const uint32_t nodeCount = nodes.size / NodeBytes, planeCount = planes.size / PlaneBytes;
        for (uint32_t depth = 0; node >= 0 && depth <= nodeCount; depth++)
        {
            if (static_cast<uint32_t>(node) >= nodeCount) return -1;
            const uint8_t* n = nodes.data + size_t(node) * NodeBytes;
            const int32_t planeNum = I32(n);
            if (planeNum < 0 || static_cast<uint32_t>(planeNum) >= planeCount) return -1;
            const uint8_t* pl = planes.data + size_t(planeNum) * PlaneBytes;
            const float d = p[0] * F32(pl) + p[1] * F32(pl + 4) + p[2] * F32(pl + 8) - F32(pl + 12);
            node = I32(n + 4 + (d < 0 ? 4 : 0));
        }
        if (node >= 0) return -1;
        const int leaf = -1 - node;
        return static_cast<uint32_t>(leaf) < LeafCount() ? leaf : -1;
    }

    int LeafCluster(int leaf) const
    {
        if (leaf < 0 || static_cast<uint32_t>(leaf) >= LeafCount()) return -1;
        return static_cast<int16_t>(U16(leafs.data + size_t(leaf) * LeafBytes() + 4));
    }

    // The potentially visible set of `cluster` in `out` (RowBytes() bytes). False when the data is damaged.
    bool Row(int cluster, uint8_t* out) const
    {
        if (cluster < 0 || cluster >= ClusterCount()) return false;
        const uint32_t offset = static_cast<uint32_t>(I32(visibility.data + 4 + size_t(cluster) * 8));
        if (offset >= visibility.size) return false;
        const uint8_t* in = visibility.data + offset;
        const uint8_t* end = visibility.data + visibility.size;
        const uint32_t rowBytes = RowBytes();
        uint32_t done = 0;
        while (done < rowBytes)
        {
            if (in >= end) return false;
            if (*in) { out[done++] = *in++; continue; }
            if (in + 1 >= end) return false;
            for (uint32_t run = in[1]; run && done < rowBytes; run--) out[done++] = 0;
            in += 2;
        }
        return true;
    }
};

// The static props of the map's game lump: where each sits and which leaves it touches.
struct StaticProps
{
    std::vector<float> origins;             // three floats per prop
    std::vector<uint16_t> firstLeaf, leafCount;
    std::vector<uint16_t> leaves;           // the lump's leaf list
    size_t Count() const { return firstLeaf.size(); }
};

// The 'sprp' lump: int dictionary entries, 128 byte model names, int leaf entries, 16 bit leaf numbers,
// int prop entries, then the props. Every prop version starts with origin (12), angles (12), model
// index, first leaf and leaf count (2 each), so the version does not matter: the stride is what is left
// divided by the count.
inline bool ParseStaticProps(const uint8_t* d, uint32_t size, StaticProps& out)
{
    out = {};
    uint64_t at = 4;
    if (size < at) return false;
    const int64_t dict = I32(d);
    if (dict < 0 || at + uint64_t(dict) * 128 + 4 > size) return false;
    at += uint64_t(dict) * 128;
    const int64_t leafCount = I32(d + at);
    at += 4;
    if (leafCount < 0 || at + uint64_t(leafCount) * 2 + 4 > size) return false;
    out.leaves.resize(size_t(leafCount));
    memcpy(out.leaves.data(), d + at, size_t(leafCount) * 2);
    at += uint64_t(leafCount) * 2;
    const int64_t props = I32(d + at);
    at += 4;
    if (props < 0) return false;
    if (props == 0) return true;
    const uint64_t left = size - at;
    if (left % uint64_t(props) || left / uint64_t(props) < 30) return false;
    const size_t stride = size_t(left / uint64_t(props));
    out.origins.reserve(size_t(props) * 3);
    for (int64_t i = 0; i < props; i++)
    {
        const uint8_t* p = d + at + size_t(i) * stride;
        for (int k = 0; k < 3; k++) out.origins.push_back(F32(p + 4 * k));
        out.firstLeaf.push_back(U16(p + 26));
        out.leafCount.push_back(U16(p + 28));
    }
    return true;
}

// A game lump's place in the file, from the directory in lump 35.
struct GameLumpEntry { uint32_t fileOffset = 0, fileLength = 0; uint16_t flags = 0, version = 0; };

inline bool FindGameLump(const uint8_t* dir, uint32_t size, uint32_t id, GameLumpEntry& out)
{
    if (size < 4) return false;
    const int32_t count = I32(dir);
    if (count < 0 || 4 + uint64_t(count) * 16 > size) return false;
    for (int32_t i = 0; i < count; i++)
    {
        const uint8_t* e = dir + 4 + size_t(i) * 16;
        if (static_cast<uint32_t>(I32(e)) != id) continue;
        out.flags = U16(e + 4);
        out.version = U16(e + 6);
        out.fileOffset = static_cast<uint32_t>(I32(e + 8));
        out.fileLength = static_cast<uint32_t>(I32(e + 12));
        return true;
    }
    return false;
}

// The clusters the props touch, ascending and without repeats: those of each prop's origin leaf and of the
// leaves listed for it.
inline std::vector<int> ClustersOfProps(const BspView& view, const StaticProps& props)
{
    std::vector<int> clusters;
    auto add = [&](int cluster) { if (cluster >= 0) clusters.push_back(cluster); };
    for (size_t i = 0; i < props.Count(); i++)
    {
        add(view.LeafCluster(view.PointLeaf(&props.origins[i * 3])));
        const size_t first = props.firstLeaf[i], count = props.leafCount[i];
        if (first + count <= props.leaves.size())
            for (size_t k = 0; k < count; k++) add(view.LeafCluster(props.leaves[first + k]));
    }
    std::sort(clusters.begin(), clusters.end());
    clusters.erase(std::unique(clusters.begin(), clusters.end()), clusters.end());
    return clusters;
}

inline uint64_t HashRow(const uint8_t* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
    {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// The visit lists of one map. Setup, Fill and Publish are the build, in that order (Fill on any number of
// threads, each with its own share); Find is the lookup, once Publish has run.
class Prepared
{
public:
    // Keeps the lumps alive and indexes the world lights. `lights` is the world light lump.
    bool Setup(const BspView& view, std::vector<std::shared_ptr<const uint8_t[]>> keep, const uint8_t* lights, uint32_t lightBytes,
               std::vector<int> clusters, uint64_t maxBytes)
    {
        if (!view.Valid() || lightBytes % lightcache::WlSize || !clusters.size()) return false;
        view_ = view;
        keep_ = std::move(keep);
        lights_ = reinterpret_cast<const char*>(lights);
        lightCount_ = static_cast<int>(lightBytes / lightcache::WlSize);
        if (lightCount_ <= 0) return false;
        index_.reset(lightcache::BuildIndex(lights_, lightCount_));
        clusters_ = std::move(clusters);
        slots_.assign(clusters_.size(), {});
        maxBytes_ = maxBytes;
        return true;
    }

    // Slots job, job + jobs, ... of the clusters.
    void Fill(uint32_t job, uint32_t jobs)
    {
        const uint32_t rowBytes = view_.RowBytes();
        std::vector<uint64_t> bits;
        for (size_t k = job; k < slots_.size(); k += jobs)
        {
            Slot& slot = slots_[k];
            slot.row.resize(rowBytes);
            if (!view_.Row(clusters_[k], slot.row.data())) { slot.row.clear(); continue; }
            lightcache::SelectLights(*index_, slot.row.data(), bits);
            lightcache::ListLights(bits, slot.list);
            const uint64_t bytes = slot.list.size() * sizeof(int) + rowBytes;
            if (used_.fetch_add(bytes, std::memory_order_relaxed) + bytes > maxBytes_) { slot.list.clear(); slot.row.clear(); }
        }
    }

    // Builds the lookup. Game thread, after every Fill.
    void Publish()
    {
        table_.clear();
        for (uint32_t k = 0; k < slots_.size(); k++)
            if (!slots_[k].row.empty()) table_.push_back({ HashRow(slots_[k].row.data(), slots_[k].row.size()), k });
        std::sort(table_.begin(), table_.end(), [](const Entry& a, const Entry& b) { return a.hash < b.hash || (a.hash == b.hash && a.slot < b.slot); });
        ready_.store(true, std::memory_order_release);
    }

    // The list for the row `vis` of the engine's light array, or nullptr.
    const int* Find(const char* lights, int n, const uint8_t* vis, int& count)
    {
        if (!ready_.load(std::memory_order_acquire) || !Accepts(lights, n)) return nullptr;
        const uint32_t rowBytes = view_.RowBytes();
        const uint64_t hash = HashRow(vis, rowBytes);
        auto it = std::lower_bound(table_.begin(), table_.end(), hash, [](const Entry& e, uint64_t h) { return e.hash < h; });
        for (; it != table_.end() && it->hash == hash; ++it)
        {
            const Slot& slot = slots_[it->slot];
            if (memcmp(slot.row.data(), vis, rowBytes)) continue;
            hits_.fetch_add(1, std::memory_order_relaxed);
            count = static_cast<int>(slot.list.size());
            return slot.list.data();
        }
        misses_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    // Whether the engine's light array has the same lights (cluster, style and type, the fields the lists
    // are built from) as the lump. Decided on the first lookup.
    bool Accepts(const char* lights, int n)
    {
        int state = accepted_.load(std::memory_order_acquire);
        if (state == 0)
        {
            state = SameLights(lights, n) ? 1 : 2;
            accepted_.store(state, std::memory_order_release);
        }
        return state == 1;
    }
    bool Ready() const { return ready_.load(std::memory_order_acquire); }
    bool Rejected() const { return accepted_.load(std::memory_order_relaxed) == 2; }
    size_t Lists() const { return table_.size(); }
    uint64_t Hits() const { return hits_.load(std::memory_order_relaxed); }
    uint64_t Misses() const { return misses_.load(std::memory_order_relaxed); }
    uint64_t Bytes() const { return used_.load(std::memory_order_relaxed); }

private:
    struct Slot { std::vector<uint8_t> row; std::vector<int> list; };
    struct Entry { uint64_t hash; uint32_t slot; };

    bool SameLights(const char* lights, int n) const
    {
        if (n != lightCount_ || !lights) return false;
        for (int i = 0; i < n; i++)
        {
            const char* a = lights + size_t(i) * lightcache::WlSize;
            const char* b = lights_ + size_t(i) * lightcache::WlSize;
            if (memcmp(a + lightcache::WlCluster, b + lightcache::WlCluster, 4) || memcmp(a + lightcache::WlType, b + lightcache::WlType, 4) ||
                memcmp(a + lightcache::WlStyle, b + lightcache::WlStyle, 4))
                return false;
        }
        return true;
    }

    BspView view_;
    std::vector<std::shared_ptr<const uint8_t[]>> keep_;
    const char* lights_ = nullptr;
    int lightCount_ = 0;
    std::unique_ptr<lightcache::Index> index_;
    std::vector<int> clusters_;
    std::vector<Slot> slots_;
    std::vector<Entry> table_;
    uint64_t maxBytes_ = 0;
    std::atomic<uint64_t> used_{ 0 }, hits_{ 0 }, misses_{ 0 };
    std::atomic<bool> ready_{ false };
    std::atomic<int> accepted_{ 0 };   // 0 not decided, 1 the engine's lights are the lump's, 2 they differ
};
}
