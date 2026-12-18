// Material and texture names: the stock normalisation and one hash table per kind of object.
//
// The stock FindMaterialEx turns a caller's name into a key in four steps (observed, see matcache.h and
// docs/materialsystem-rewrite.md section 3.2): a leading '!' marks a manually created material and is
// dropped, the name is lower-cased, Q_StripExtension removes the last extension, and backslashes become
// slashes. The key is the symbol of the result plus the manual flag. NameTable answers the same question
// with one hash lookup and no allocation.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace g64ms {

// The engine refuses a name when strlen + 1 is above this (FindMaterialEx returns null).
constexpr size_t kMaxNameBytes = 0x104;

struct NormalizedName {
    char text[kMaxNameBytes];
    uint16_t length = 0;
    bool manual = false;

    std::string_view view() const { return std::string_view(text, length); }
};

// Returns false when `raw` is longer than the stock limit (the caller answers "not found").
bool NormalizeName(std::string_view raw, NormalizedName& out);

// A map from normalised name (and manual flag) to a caller-chosen 32-bit value. Open addressing, 16-byte
// slots, names kept once in an append-only arena. A hash hit is confirmed by comparing the stored name, so
// a collision costs one compare and never gives a wrong answer. Not thread-safe: the game thread owns it.
class NameTable {
public:
    static constexpr uint32_t kNotFound = 0xFFFFFFFFu;

    NameTable();

    uint32_t find(const NormalizedName& name) const;
    // Returns false and changes nothing when the name is already present.
    bool insert(const NormalizedName& name, uint32_t value);
    // Returns false when the name is not present.
    bool erase(const NormalizedName& name);
    // Replaces the value of a present name; false when it is not present.
    bool assign(const NormalizedName& name, uint32_t value);

    size_t size() const { return live_; }
    size_t slotCount() const { return slots_.size(); }
    size_t arenaBytes() const { return arena_.size(); }

    // Calls visit(name, manual, value) for every entry, in table order.
    template <class Visitor>
    void forEach(Visitor&& visit) const {
        for (const Slot& slot : slots_) {
            if (slot.nameOffset >= kDeleted) continue;
            const uint8_t flags = static_cast<uint8_t>(arena_[slot.nameOffset]);
            const uint16_t length = nameLength(slot.nameOffset);
            visit(std::string_view(&arena_[slot.nameOffset + kNameHeader], length), (flags & 1) != 0, slot.value);
        }
    }

private:
    static constexpr uint32_t kEmpty = 0xFFFFFFFFu;
    static constexpr uint32_t kDeleted = 0xFFFFFFFEu;
    static constexpr uint32_t kNameHeader = 3;   // flags byte, 16-bit length

    struct Slot {
        uint64_t hash;
        uint32_t value;
        uint32_t nameOffset;
    };

    static uint64_t hashOf(const NormalizedName& name);
    uint16_t nameLength(uint32_t offset) const;
    bool matches(const Slot& slot, uint64_t hash, const NormalizedName& name) const;
    // The slot holding `name`, or the first free slot of its probe sequence (found == false).
    size_t probe(uint64_t hash, const NormalizedName& name, bool& found) const;
    void grow();

    std::vector<Slot> slots_;
    std::vector<char> arena_;
    size_t live_ = 0;
    size_t used_ = 0;        // live entries plus tombstones: what the load factor counts
};

}   // namespace g64ms
