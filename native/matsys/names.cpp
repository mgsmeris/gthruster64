#include "names.h"

#include <cstdint>
#include <cstring>

namespace g64ms {

namespace {

constexpr uint64_t kMultiplyA = 0x9E3779B97F4A7C15ull;
constexpr uint64_t kMultiplyB = 0xC2B2AE3D27D4EB4Full;
constexpr size_t kInitialSlots = 256;

bool isPathSeparator(char c) { return c == '/' || c == '\\'; }

// Q_StripExtension (tier1/strtools.cpp V_StripExtension) on a buffer of `size` bytes: the text before the
// last '.' unless a path separator comes first or the dot is the first character.
size_t strippedLength(const char* text, size_t length, size_t size) {
    if (length == 0) return 0;
    size_t end = length - 1;
    while (end > 0 && text[end] != '.' && !isPathSeparator(text[end])) --end;
    if (end > 0 && !isPathSeparator(text[end]) && end < size) return end;
    return length;
}

uint64_t finalMix(uint64_t h) {
    h ^= h >> 32;
    h *= kMultiplyB;
    h ^= h >> 29;
    return h;
}

}   // namespace

bool NormalizeName(std::string_view raw, NormalizedName& out) {
    if (raw.size() + 1 > kMaxNameBytes) return false;

    out.manual = !raw.empty() && raw.front() == '!';
    if (out.manual) raw.remove_prefix(1);

    char lowered[kMaxNameBytes];
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        lowered[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    }
    // The stock buffer size argument is the length of the whole input plus one, which is what bounds the strip.
    const size_t bufferSize = raw.size() + 1 + (out.manual ? 1 : 0);
    const size_t length = strippedLength(lowered, raw.size(), bufferSize);

    for (size_t i = 0; i < length; ++i) out.text[i] = lowered[i] == '\\' ? '/' : lowered[i];
    out.text[length] = '\0';
    out.length = static_cast<uint16_t>(length);
    return true;
}

NameTable::NameTable() : slots_(kInitialSlots, Slot{0, 0, kEmpty}) {}

uint64_t NameTable::hashOf(const NormalizedName& name) {
    uint64_t h = (name.manual ? kMultiplyB : kMultiplyA) ^ (uint64_t{name.length} * kMultiplyA);
    const char* p = name.text;
    size_t left = name.length;
    while (left >= 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);
        h = (h ^ word) * kMultiplyA;
        h ^= h >> 31;
        p += 8;
        left -= 8;
    }
    if (left) {
        uint64_t word = 0;
        std::memcpy(&word, p, left);
        h = (h ^ word) * kMultiplyB;
    }
    return finalMix(h);
}

uint16_t NameTable::nameLength(uint32_t offset) const {
    uint16_t length;
    std::memcpy(&length, &arena_[offset + 1], sizeof(length));
    return length;
}

bool NameTable::matches(const Slot& slot, uint64_t hash, const NormalizedName& name) const {
    if (slot.hash != hash) return false;
    const uint8_t flags = static_cast<uint8_t>(arena_[slot.nameOffset]);
    if ((flags & 1) != (name.manual ? 1 : 0)) return false;
    if (nameLength(slot.nameOffset) != name.length) return false;
    return std::memcmp(&arena_[slot.nameOffset + kNameHeader], name.text, name.length) == 0;
}

size_t NameTable::probe(uint64_t hash, const NormalizedName& name, bool& found) const {
    const size_t mask = slots_.size() - 1;
    size_t index = static_cast<size_t>(hash) & mask;
    size_t firstFree = SIZE_MAX;
    for (;;) {
        const Slot& slot = slots_[index];
        if (slot.nameOffset == kEmpty) {
            found = false;
            return firstFree != SIZE_MAX ? firstFree : index;
        }
        if (slot.nameOffset == kDeleted) {
            if (firstFree == SIZE_MAX) firstFree = index;
        } else if (matches(slot, hash, name)) {
            found = true;
            return index;
        }
        index = (index + 1) & mask;
    }
}

uint32_t NameTable::find(const NormalizedName& name) const {
    bool found;
    const size_t index = probe(hashOf(name), name, found);
    return found ? slots_[index].value : kNotFound;
}

bool NameTable::insert(const NormalizedName& name, uint32_t value) {
    // Three quarters full counts tombstones, so a table that churns names is rebuilt instead of probing forever.
    if ((used_ + 1) * 4 > slots_.size() * 3) grow();

    const uint64_t hash = hashOf(name);
    bool found;
    const size_t index = probe(hash, name, found);
    if (found) return false;

    Slot& slot = slots_[index];
    if (slot.nameOffset == kEmpty) ++used_;
    slot.hash = hash;
    slot.value = value;
    slot.nameOffset = static_cast<uint32_t>(arena_.size());
    arena_.push_back(name.manual ? 1 : 0);
    arena_.insert(arena_.end(), reinterpret_cast<const char*>(&name.length),
                  reinterpret_cast<const char*>(&name.length) + sizeof(name.length));
    arena_.insert(arena_.end(), name.text, name.text + name.length);
    ++live_;
    return true;
}

bool NameTable::erase(const NormalizedName& name) {
    bool found;
    const size_t index = probe(hashOf(name), name, found);
    if (!found) return false;
    slots_[index].nameOffset = kDeleted;
    --live_;
    return true;
}

bool NameTable::assign(const NormalizedName& name, uint32_t value) {
    bool found;
    const size_t index = probe(hashOf(name), name, found);
    if (!found) return false;
    slots_[index].value = value;
    return true;
}

void NameTable::grow() {
    // Doubling when the live entries alone fill half the table, otherwise a same-size rebuild that drops tombstones.
    size_t capacity = slots_.size();
    if (live_ * 2 >= capacity) capacity *= 2;

    std::vector<Slot> old(capacity, Slot{0, 0, kEmpty});
    old.swap(slots_);
    const size_t mask = capacity - 1;
    for (const Slot& slot : old) {
        if (slot.nameOffset >= kDeleted) continue;
        size_t index = static_cast<size_t>(slot.hash) & mask;
        while (slots_[index].nameOffset != kEmpty) index = (index + 1) & mask;
        slots_[index] = slot;
    }
    used_ = live_;
}

}   // namespace g64ms
