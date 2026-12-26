// The merged view of a model and the models it includes: virtualmodel_t (docs/datacache-rewrite.md 3.5).
//
// The merge is the SDK's virtualmodel_t::AppendModels (public/studio_virtualmodel.cpp) written over header
// byte images. It is a pure function of those images except for the two things the SDK does to the headers
// while merging (bone flags of the root, pose parameter ranges of the group that declared the pose); the
// images are therefore passed mutable. The result is one block laid out as the engine and client read it.
//
// Most of a merge is matching names: a player model has a few sequences of its own and includes a header with over a thousand
// animations. Every header's names are therefore numbered once (HeaderNames), and a merge matches numbers.
#pragma once
#include "gmod/imdlcache_gmod.h"
#include "gmod/studio_gmod.h"
#include "name_ids.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace g64dc {

// The numbers of a header's sequence labels, animation names and bone names, by index. Good for as long as the header is.
struct HeaderNames {
    std::vector<uint32_t> sequences, animations, bones;
};

HeaderNames numberNames(uint8_t* header, size_t size, NameIds& ids);

// Which index a name has in the model being merged. Starting over costs nothing: an entry of an earlier merge has another epoch.
class NameSlots {
public:
    static constexpr int32_t kAbsent = -1;

    void startOver();
    int32_t find(uint32_t name) const { return name < slots_.size() && slots_[name].epoch == epoch_ ? slots_[name].index : kAbsent; }
    // The first index entered for a name stays.
    void enter(uint32_t name, int32_t index);

private:
    struct Slot {
        uint32_t epoch = 0;   // 0: never entered
        int32_t index = 0;
    };
    std::vector<Slot> slots_;   // by name number; names are numbered at any time, so a number past the end is one not entered yet
    uint32_t epoch_ = 0;
};

// What one merge matches names in, kept from merge to merge for its memory. Resolving an include can load it and merge its own
// includes, in the middle of the outer merge: each depth of nesting needs a scratch of its own.
struct MergeScratch {
    NameSlots sequences, animations, bones;
};

// A header the merge resolved an include name to. `handle` is what the group's cache slot holds.
struct IncludedModel {
    MdlHandle handle = kInvalidMdlHandle;
    uint8_t* header = nullptr;
    size_t headerSize = 0;
    const HeaderNames* names = nullptr;   // of `header`, whenever there is one
};

using IncludeResolver = std::function<IncludedModel(const char* modelName)>;

class VirtualModel {
public:
    // Merges `root` with its includes, depth first. Every include name is passed
    // to `resolve` once, in the SDK's order (all direct includes of a level before the first recursion).
    // `scratch` is in use until build returns.
    static std::unique_ptr<VirtualModel> build(const IncludedModel& root, MergeScratch& scratch, const IncludeResolver& resolve);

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
