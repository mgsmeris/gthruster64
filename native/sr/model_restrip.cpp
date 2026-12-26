#include "model_restrip.h"

#include <algorithm>
#include <array>

namespace sr {

namespace {

constexpr int kBoneIdLimit = 256;

class BoneSet {
public:
    bool contains(uint16_t bone) const { return (words_[bone >> 6] >> (bone & 63)) & 1; }
    void add(uint16_t bone) { words_[bone >> 6] |= uint64_t{1} << (bone & 63); }

private:
    std::array<uint64_t, kBoneIdLimit / 64> words_{};
};

struct Palette {
    explicit Palette(uint16_t firstBone) : bones{firstBone} {}
    std::vector<uint16_t> bones;
    BoneSet members;   // of the slots from 1 on
};

// The distinct bones of one triangle, at most nine.
struct TriangleBones {
    uint16_t bone[9];
    int count = 0;
    void add(uint16_t id) {
        for (int i = 0; i < count; ++i)
            if (bone[i] == id) return;
        bone[count++] = id;
    }
};

// A run of consecutive triangles shares a palette until the next triangle has another bone in slot 0 or would need a slot beyond `hardwareBones`.
void planSequential(const VertexBones* vertices, const uint16_t* indices, const uint16_t* firstBones, size_t triangleCount, int hardwareBones, PalettePlan* plan) {
    Palette current(0);
    bool open = false;
    const auto closeRun = [&] {
        if (open) plan->palettes.push_back(std::move(current.bones));
        open = false;
    };
    for (size_t t = 0; t < triangleCount; ++t) {
        TriangleBones needed;
        for (int corner = 0; corner < 3; ++corner) {
            const VertexBones& vertex = vertices[indices[t * 3 + corner]];
            for (int k = 0; k < vertex.count; ++k) needed.add(vertex.bone[k]);
        }
        int missing = 0;
        for (int k = 0; k < needed.count; ++k) missing += !current.members.contains(needed.bone[k]);
        if (open && (current.bones[0] != firstBones[t] || static_cast<int>(current.bones.size()) + missing > hardwareBones)) closeRun();
        if (!open) current = Palette(firstBones[t]);
        open = true;
        for (int k = 0; k < needed.count; ++k) {
            if (current.members.contains(needed.bone[k])) continue;
            current.members.add(needed.bone[k]);
            current.bones.push_back(needed.bone[k]);
        }
        plan->trianglePalette[t] = static_cast<uint16_t>(plan->palettes.size());
    }
    closeRun();
}

}   // namespace

void planPalettes(const VertexBones* vertices, const uint16_t* indices, const uint16_t* firstBones, size_t triangleCount, int modelBones, int hardwareBones,
                   PaletteOrder order, PalettePlan* plan) {
    plan->palettes.clear();
    plan->trianglePalette.assign(triangleCount, 0);
    plan->triangleWeightClass.assign(triangleCount, 1);

    for (size_t t = 0; t < triangleCount; ++t) {
        uint8_t weightClass = 1;
        for (int corner = 0; corner < 3; ++corner) weightClass = std::max(weightClass, vertices[indices[t * 3 + corner]].count);
        plan->triangleWeightClass[t] = std::min<uint8_t>(weightClass, 3);
    }

    if (modelBones < hardwareBones) {
        for (size_t t = 0; t < triangleCount; ++t) {
            if (t == 0 || firstBones[t] != firstBones[t - 1]) {
                std::vector<uint16_t>& whole = plan->palettes.emplace_back(static_cast<size_t>(modelBones) + 1);
                whole[0] = firstBones[t];
                for (size_t slot = 1; slot < whole.size(); ++slot) whole[slot] = static_cast<uint16_t>(slot - 1);
            }
            plan->trianglePalette[t] = static_cast<uint16_t>(plan->palettes.size() - 1);
        }
        return;
    }

    if (order == PaletteOrder::Sequential) {
        planSequential(vertices, indices, firstBones, triangleCount, hardwareBones, plan);
        return;
    }

    // First fit with the fewest new bones: a triangle joins the palette it adds the least to, and opens a new one when
    // none has room. The .vtx lists triangles by locality, so a palette fills with neighbouring triangles.
    std::vector<Palette> open;
    for (size_t t = 0; t < triangleCount; ++t) {
        TriangleBones needed;
        for (int corner = 0; corner < 3; ++corner) {
            const VertexBones& vertex = vertices[indices[t * 3 + corner]];
            for (int k = 0; k < vertex.count; ++k) needed.add(vertex.bone[k]);
        }

        size_t best = open.size();
        int bestMissing = hardwareBones + 1;
        for (size_t p = 0; p < open.size() && bestMissing > 0; ++p) {
            if (open[p].bones[0] != firstBones[t]) continue;
            int missing = 0;
            for (int k = 0; k < needed.count; ++k) missing += !open[p].members.contains(needed.bone[k]);
            if (missing < bestMissing && static_cast<int>(open[p].bones.size()) + missing <= hardwareBones) {
                best = p;
                bestMissing = missing;
            }
        }
        if (best == open.size()) open.emplace_back(firstBones[t]);
        Palette& palette = open[best];
        for (int k = 0; k < needed.count; ++k) {
            if (palette.members.contains(needed.bone[k])) continue;
            palette.members.add(needed.bone[k]);
            palette.bones.push_back(needed.bone[k]);
        }
        plan->trianglePalette[t] = static_cast<uint16_t>(best);
    }
    plan->palettes.reserve(open.size());
    for (Palette& palette : open) plan->palettes.push_back(std::move(palette.bones));
}

}   // namespace sr
