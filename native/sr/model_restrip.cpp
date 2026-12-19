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
    std::vector<uint16_t> bones;
    BoneSet members;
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

// A run of consecutive triangles shares a palette until the next triangle would need a slot beyond `hardwareBones`.
void planSequential(const VertexBones* vertices, const uint16_t* indices, size_t triangleCount, int hardwareBones, PalettePlan* plan) {
    Palette current;
    bool open = false;
    const auto closeRun = [&] {
        if (open) plan->palettes.push_back(std::move(current.bones));
        current = Palette{};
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
        if (open && static_cast<int>(current.bones.size()) + missing > hardwareBones) closeRun();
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

void planPalettes(const VertexBones* vertices, const uint16_t* indices, size_t triangleCount, int modelBones, int hardwareBones,
                   PaletteOrder order, PalettePlan* plan) {
    plan->palettes.clear();
    plan->trianglePalette.assign(triangleCount, 0);
    plan->triangleWeightClass.assign(triangleCount, 1);

    for (size_t t = 0; t < triangleCount; ++t) {
        uint8_t weightClass = 1;
        for (int corner = 0; corner < 3; ++corner) weightClass = std::max(weightClass, vertices[indices[t * 3 + corner]].count);
        plan->triangleWeightClass[t] = std::min<uint8_t>(weightClass, 3);
    }

    if (modelBones <= hardwareBones) {
        std::vector<uint16_t> identity(static_cast<size_t>(std::max(modelBones, 1)));
        for (size_t i = 0; i < identity.size(); ++i) identity[i] = static_cast<uint16_t>(i);
        plan->palettes.push_back(std::move(identity));
        plan->identity = true;
        return;
    }
    plan->identity = false;

    if (order == PaletteOrder::Sequential) {
        planSequential(vertices, indices, triangleCount, hardwareBones, plan);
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
            int missing = 0;
            for (int k = 0; k < needed.count; ++k) missing += !open[p].members.contains(needed.bone[k]);
            if (missing < bestMissing && static_cast<int>(open[p].bones.size()) + missing <= hardwareBones) {
                best = p;
                bestMissing = missing;
            }
        }
        if (best == open.size()) open.emplace_back();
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
