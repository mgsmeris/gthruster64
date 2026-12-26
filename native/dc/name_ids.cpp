#include "name_ids.h"

#include <cstring>

namespace g64dc {
namespace {

constexpr size_t kFirstBuckets = 4096;
constexpr uint64_t kFnvBasis = 0xCBF29CE484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001B3ull;

// What tolower and _stricmp do in the "C" locale, the only one this DLL's runtime has.
char folded(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

}   // namespace

uint32_t NameIds::idOf(const char* name) {
    if ((names_.size() + 1) * 2 > buckets_.size()) grow();
    // The folded text goes to the end of the arena, and is taken off again when the name is known.
    const size_t text = texts_.size();
    uint64_t hash = kFnvBasis;
    for (const char* at = name; *at; ++at) {
        const char c = folded(*at);
        texts_.push_back(c);
        hash = (hash ^ static_cast<unsigned char>(c)) * kFnvPrime;
    }
    texts_.push_back('\0');

    const size_t mask = buckets_.size() - 1;
    size_t bucket = static_cast<size_t>(hash) & mask;
    for (; buckets_[bucket]; bucket = (bucket + 1) & mask) {
        const uint32_t known = buckets_[bucket] - 1;
        if (names_[known].hash != hash || std::strcmp(&texts_[names_[known].text], &texts_[text]) != 0) continue;
        texts_.resize(text);
        return known;
    }
    const auto number = static_cast<uint32_t>(names_.size());
    names_.push_back({hash, text});
    buckets_[bucket] = number + 1;
    return number;
}

void NameIds::grow() {
    buckets_.assign(buckets_.empty() ? kFirstBuckets : buckets_.size() * 2, 0);
    const size_t mask = buckets_.size() - 1;
    for (size_t i = 0; i < names_.size(); ++i) {
        size_t bucket = static_cast<size_t>(names_[i].hash) & mask;
        while (buckets_[bucket]) bucket = (bucket + 1) & mask;
        buckets_[bucket] = static_cast<uint32_t>(i) + 1;
    }
}

void NameIds::clear() {
    names_.clear();
    texts_.clear();
    buckets_.clear();
}

}   // namespace g64dc
