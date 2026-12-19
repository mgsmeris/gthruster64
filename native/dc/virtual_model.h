// The merged view of a model and the models it includes: virtualmodel_t (docs/datacache-rewrite.md 3.5).
//
// The merge is the SDK's virtualmodel_t::AppendModels (public/studio_virtualmodel.cpp) written over header
// byte images. It is a pure function of those images except for the two things the SDK does to the headers
// while merging (bone flags of the root, pose parameter ranges of the group that declared the pose); the
// images are therefore passed mutable. The result is one block laid out as the engine and client read it.
#pragma once
#include "gmod/imdlcache_gmod.h"
#include "gmod/studio_gmod.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace g64dc {

// A header the merge resolved an include name to. `handle` is what the group's cache slot holds.
struct IncludedModel {
    MdlHandle handle = kInvalidMdlHandle;
    uint8_t* header = nullptr;
    size_t headerSize = 0;
};

using IncludeResolver = std::function<IncludedModel(const char* modelName)>;

class VirtualModel {
public:
    // Merges `rootHeader` (of model `rootHandle`) with its includes, depth first. Every include name is passed
    // to `resolve` once, in the SDK's order (all direct includes of a level before the first recursion).
    static std::unique_ptr<VirtualModel> build(MdlHandle rootHandle, uint8_t* rootHeader, size_t rootSize, const IncludeResolver& resolve);

    VirtualModel(const VirtualModel&) = delete;
    VirtualModel& operator=(const VirtualModel&) = delete;

    // The virtualmodel_t the callers read (virtualmodel::Size bytes).
    const void* image() const { return image_; }
    // The handles of the included models (group 1 on), each of which was resolved with a reference taken.
    const std::vector<MdlHandle>& includes() const { return includes_; }
    // virtualmodel_t::m_autoplaySequences.
    const uint16_t* autoplay() const { return autoplay_.data(); }
    int autoplayCount() const { return static_cast<int>(autoplay_.size()); }

    ~VirtualModel();

private:
    struct Merge;
    VirtualModel() = default;

    alignas(16) uint8_t image_[virtualmodel::Size] = {};
    std::vector<MdlHandle> includes_;
    std::vector<uint16_t> autoplay_;
    std::vector<std::unique_ptr<uint8_t[]>> storage_;   // the element arrays the image's vectors point to
};

// Sequence indexes of a model that has no virtual model and sets AUTOPLAY, in order.
std::vector<uint16_t> localAutoplaySequences(const uint8_t* header, size_t size);

}   // namespace g64dc
