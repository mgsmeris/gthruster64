// Numbers for the names of sequences, animations and bones: two names have the same number exactly when they are equal without
// regard to ASCII case. A virtual model is merged on these numbers (virtual_model.h), so a name is hashed once per header it stands
// in and not once per model that includes the header.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace g64dc {

// Game thread only. A number stays good until clear().
class NameIds {
public:
    // The number of `name`; the first name asked for has 0, each new one the next.
    uint32_t idOf(const char* name);
    size_t size() const { return names_.size(); }
    void clear();

private:
    struct Name {
        uint64_t hash;
        size_t text;   // where its folded, NUL terminated text starts in texts_
    };
    void grow();

    std::vector<Name> names_;
    std::vector<char> texts_;
    std::vector<uint32_t> buckets_;   // open addressing, a power of two: the number plus one, 0 for a free bucket
};

}   // namespace g64dc
