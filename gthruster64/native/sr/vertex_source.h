// How a model's vertex data is addressed: the .vvd's raw vertex array, through its fixup table when it has one.
#pragma once
#include "mdl_view.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sr {

class VertexSource {
public:
    bool open(const VvdView& vvd, std::string* error) {
        int64_t count = 0;
        vertices_ = vvd.vertices(&count);
        tangents_ = vvd.tangents(&count);
        rawCount_ = count;
        if (!vertices_) {
            *error = "vvd: no vertex block";
            return false;
        }
        const VvdHeader& header = vvd.header();
        // The LOD 0 order: every fixup run, in table order. Lower LODs index the same array: studiomdl sorts each
        // mesh's vertices by LOD, so a LOD's vertices are a prefix of the mesh's run (checked on the corpus).
        for (int i = 0; i < header.numFixups; ++i) {
            const VvdFixup* fixup = vvd.fixup(i);
            if (!fixup) {
                *error = "vvd: fixup " + std::to_string(i) + " does not fit";
                return false;
            }
            for (int v = 0; v < fixup->numVertexes; ++v) flat_.push_back(static_cast<uint32_t>(fixup->sourceVertexId + v));
        }
        return true;
    }

    // Raw index of vertex `position` of the LOD 0 order, or -1.
    int64_t rawIndex(int64_t position) const {
        if (position < 0) return -1;
        if (flat_.empty()) return position < rawCount_ ? position : -1;
        return position < static_cast<int64_t>(flat_.size()) ? flat_[static_cast<size_t>(position)] : -1;
    }
    const VvdVertex& vertex(int64_t raw) const { return vertices_[raw]; }
    bool hasTangents() const { return tangents_ != nullptr; }
    Vec4 tangent(int64_t raw) const { return tangents_ ? tangents_[raw] : Vec4{0, 0, 0, 1}; }

private:
    const VvdVertex* vertices_ = nullptr;
    const Vec4* tangents_ = nullptr;
    int64_t rawCount_ = 0;
    std::vector<uint32_t> flat_;
};

}   // namespace sr
