// Fakes of the two material system services the model build uses (geometry_api.h), for the offline tests: a geometry
// service that keeps every blob it is given and counts creations and releases, and a material source that answers
// every path with a deterministic material of one of several vertex formats, so a model with several skins gets groups
// in different formats, and counts the references taken on its materials.
#pragma once
#include "geometry_api.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

namespace sr::fake {

class FakeGeometryService final : public GeometryService {
public:
    struct Stored {
        GeometryDesc desc;
        std::vector<uint8_t> blob;
        bool released = false;
    };

    GeometryHandle createGeometry(const GeometryDesc& desc, std::vector<uint8_t>&& blob) override {
        std::lock_guard<std::mutex> lock(mutex_);
        const GeometryHandle handle = ++last_;
        stored_[handle] = Stored{desc, std::move(blob), false};
        ++created;
        return handle;
    }
    bool isResident(GeometryHandle handle) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return stored_.count(handle) != 0;
    }
    void releaseGeometry(GeometryHandle handle) override {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = stored_.find(handle);
        if (found == stored_.end() || found->second.released) {
            ++badReleases;
            return;
        }
        found->second.released = true;
        ++released;
    }
    // Valid until the service is destroyed, also after release (the real service defers the free).
    const Stored* find(GeometryHandle handle) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = stored_.find(handle);
        return found == stored_.end() ? nullptr : &found->second;
    }
    size_t live() const { return created - released; }

    size_t created = 0, released = 0, badReleases = 0;

private:
    mutable std::mutex mutex_;
    GeometryHandle last_ = 0;
    std::map<GeometryHandle, Stored> stored_;
};

class FakeMaterialSource final : public MaterialSource {
public:
    MaterialInfo findMaterial(const char* path) override {
        const size_t hash = std::hash<std::string>{}(path);
        MaterialInfo info;
        std::unique_ptr<int>& object = objects_[path];
        if (!object) object = std::make_unique<int>(0);
        info.material = object.get();
        info.vertexFormat = formats()[hash % formats().size()];
        info.mouthShader = hash % 17 == 0;
        info.usesEnvCubemap = hash % 5 == 0;
        info.usesFrameBuffer = hash % 11 == 0;
        info.usesBumpmap = hash % 3 == 0;
        ++lookups;
        return info;
    }
    void reportMissing(const char* path, const char* prefix) override { reports.push_back(std::string(prefix) + path); }
    // A material's object is the number of references on it.
    void retain(void* material) override { ++*static_cast<int*>(material); ++held; }
    void release(void* material) override { badReleases += (*static_cast<int*>(material))-- <= 0; --held; }
    size_t lookups = 0;
    int held = 0, badReleases = 0;               // references that are out, and releases of a material that had none
    std::vector<std::string> reports;

private:
    static const std::vector<VertexFormat>& formats() {
        static const std::vector<VertexFormat> table = {
            kStockSkinnedFormat,
            kStockSkinnedFormat | vf::userData(4),
            kStockSkinnedFormat | vf::kCompressed,
            kStockSkinnedFormat | vf::userData(4) | vf::kCompressed,
            vf::kPosition | vf::kNormal | vf::texCoord(0, 2),
            kStockSkinnedFormat | vf::kWrinkle | vf::boneWeights(3),
        };
        return table;
    }
    std::map<std::string, std::unique_ptr<int>> objects_;
};

// Materials that are loaded in the background, as our own material system does: one is there after `pollsToLoad` questions, and a third of
// them are errors. `waits` counts the answers that had to wait for a load.
class StagedMaterialSource final : public MaterialSource {
public:
    MaterialInfo findMaterial(const char* path) override { return describe(&entry(path)); }
    MaterialInfo locateMaterial(const char* path) override {
        Entry& asked = entry(path);
        loading(&asked, true);
        MaterialInfo info;
        info.material = &asked;
        info.isError = asked.hash % 3 == 0;
        return info;
    }
    void* lookUp(const char* path) override { return &entry(path); }
    bool loading(void* material, bool start) override {
        auto& asked = *static_cast<Entry*>(material);
        if (asked.loaded || (!asked.started && !start)) return false;
        asked.started = true;
        if (neverReady || asked.polls++ < pollsToLoad) return true;
        asked.loaded = true;
        return false;
    }
    MaterialInfo describe(void* material) override {
        auto& asked = *static_cast<Entry*>(material);
        if (!asked.loaded) ++waits;
        asked.loaded = true;
        MaterialInfo info;
        info.material = material;
        info.isError = asked.hash % 3 == 0;
        info.vertexFormat = asked.hash % 2 ? kStockSkinnedFormat : kStockSkinnedFormat | vf::userData(4);
        info.usesEnvCubemap = asked.hash % 5 == 0;
        info.usesBumpmap = asked.hash % 7 == 0;
        return info;
    }
    void reportMissing(const char* path, const char* prefix) override { reports.push_back(std::string(prefix) + path); }
    void retain(void* material) override { ++static_cast<Entry*>(material)->held; ++held; }
    void release(void* material) override { badReleases += static_cast<Entry*>(material)->held-- <= 0; --held; }
    // Every material is to be loaded again.
    void forget() {
        for (auto& [path, asked] : entries_) asked.loaded = asked.started = false, asked.polls = 0;
        waits = 0;
    }

    size_t started() const {
        return static_cast<size_t>(std::count_if(entries_.begin(), entries_.end(), [](const auto& entry) { return entry.second.started; }));
    }

    bool neverReady = false;
    int pollsToLoad = 0;
    int held = 0, badReleases = 0;
    size_t waits = 0, lookups = 0;
    std::vector<std::string> reports;

private:
    struct Entry {
        size_t hash = 0;
        bool loaded = false, started = false;
        int polls = 0, held = 0;
    };
    Entry& entry(const char* path) {
        ++lookups;
        Entry& found = entries_[path];
        found.hash = std::hash<std::string>{}(path);
        return found;
    }
    std::map<std::string, Entry> entries_;   // its elements stay where they are
};

}   // namespace sr::fake
