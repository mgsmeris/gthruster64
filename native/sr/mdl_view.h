// Bounds-checked, read-only views of a model's three files: .mdl, .vvd and .vtx.
//
// Every field is reached by an offset taken from the file and a stride from gmod/studio_gmod.h, never through
// a pointer member of an SDK struct. A view holds only a pointer and a size; the caller keeps the bytes alive and
// 4-byte aligned (a std::vector or any allocator result is). A reader that is handed an offset outside the
// file returns null; validate() walks the whole tree and names the first thing that does not fit.
#pragma once
#include "gmod/studio_gmod.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace sr {

class ByteView {
public:
    // Used by the recording shim on engine memory whose size it does not know: the walkers only touch what
    // the file's own offsets reach.
    static constexpr size_t kUnbounded = (std::numeric_limits<size_t>::max)() / 2;

    ByteView() = default;
    ByteView(const void* data, size_t size) : data_(static_cast<const uint8_t*>(data)), size_(size) {}

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

    // `count` elements of T at `offset`; null when any of them lies outside the view or the address is misaligned.
    template <class T>
    const T* array(int64_t offset, int64_t count) const {
        if (!inside(offset, count, sizeof(T))) return nullptr;
        const uint8_t* address = data_ + offset;
        return reinterpret_cast<uintptr_t>(address) % alignof(T) == 0 ? reinterpret_cast<const T*>(address) : nullptr;
    }
    template <class T>
    const T* one(int64_t offset) const { return array<T>(offset, 1); }

    // A NUL-terminated string starting at `offset`; null when no terminator lies inside the view.
    const char* text(int64_t offset) const;

    bool inside(int64_t offset, int64_t count, size_t stride) const {
        if (offset < 0 || count < 0 || offset > static_cast<int64_t>(size_)) return false;
        return static_cast<uint64_t>(count) * stride <= size_ - static_cast<size_t>(offset);
    }
    int64_t offsetOf(const void* inner) const { return static_cast<const uint8_t*>(inner) - data_; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

// The three files of one model, as bytes.
struct ModelFiles {
    std::vector<uint8_t> mdl, vtx, vvd;
};

// What validate() counted, for the corpus report.
struct MdlStats {
    int bodyParts = 0, models = 0, meshes = 0, eyeballs = 0, flexes = 0, textures = 0, skinFamilies = 0;
    int64_t vertices = 0;                       // sum of the models' vertex counts
    int meshVertexSumMismatch = 0;              // models whose meshes' vertex counts do not add up to numvertices
    int meshLodCountMismatch = 0;               // meshes whose per-LOD vertex counts (0x34) do not start at numvertices or grow with the LOD
};

class MdlView {
public:
    static constexpr int32_t kMinVersion = 44;
    static constexpr int32_t kMaxVersion = 49;

    // Checks the id, version and that the header fits. Everything else is checked by the accessors and validate().
    bool open(const void* data, size_t size, std::string* error);

    const MdlHeader& header() const { return *header_; }
    const ByteView& bytes() const { return bytes_; }

    const MdlBodyPart* bodyPart(int index) const;
    const MdlModel* model(const MdlBodyPart& bodyPart, int index) const;
    const MdlMesh* mesh(const MdlModel& model, int index) const;
    const MdlEyeball* eyeball(const MdlModel& model, int index) const;
    const MdlFlex* flex(const MdlMesh& mesh, int index) const;
    const MdlTexture* texture(int index) const;
    const char* textureName(int index) const;
    const char* cdTexture(int index) const;
    // The skin-ref row of one family: numSkinRef entries of texture indices.
    const int16_t* skinFamily(int family) const;
    // The model's own name when the header's 64-byte name is overridden by studiohdr2 (stock pszName).
    const char* name() const;

    // Walks every index and count the renderer follows; returns an empty string when all of them fit.
    std::string validate(MdlStats* stats) const;

private:
    ByteView bytes_;
    const MdlHeader* header_ = nullptr;
};

struct VvdStats {
    int fixups = 0;
    int64_t flatVertices = 0;       // numLODVertexes[0]
    bool hasTangents = false;
};

class VvdView {
public:
    bool open(const void* data, size_t size, std::string* error);

    const VvdHeader& header() const { return *header_; }
    const VvdFixup* fixup(int index) const { return bytes_.array<VvdFixup>(header_->fixupTableStart + int64_t{index} * sizeof(VvdFixup), 1); }
    // The raw vertex block (all LODs, before the fixups) and the tangent block (null when the file has none).
    const VvdVertex* vertices(int64_t* count) const;
    const Vec4* tangents(int64_t* count) const;

    // Checks the fixup runs against the vertex block and the per-LOD counts; empty string when consistent.
    std::string validate(VvdStats* stats) const;

    // Bytes the file occupies, found from its own offsets (for engine memory of unknown size).
    size_t extent() const;

private:
    ByteView bytes_;
    const VvdHeader* header_ = nullptr;
};

struct VtxStats {
    int meshes = 0, stripGroups = 0, strips = 0;
    int64_t vertices = 0, indices = 0;
};

// A strip group and a strip have eight more bytes in the .vtx of a version 49 model, unless the file fits the old layout: tools write
// that version with either one. The game's test for it is studiorender.dll 0x61DA0.
class VtxView {
public:
    // `mdl` is the model the file belongs to: its version, its root LOD and its meshes decide the layout.
    bool open(const void* data, size_t size, const MdlView& mdl, std::string* error);

    // Whether strip groups and strips have the old, short layout.
    bool shortLayout() const { return groupBytes_ == sizeof(VtxStripGroup); }

    const VtxHeader& header() const { return *header_; }
    const ByteView& bytes() const { return bytes_; }

    const VtxBodyPart* bodyPart(int index) const;
    const VtxModel* model(const VtxBodyPart& bodyPart, int index) const;
    const VtxModelLod* lod(const VtxModel& model, int index) const;
    const VtxMesh* mesh(const VtxModelLod& lod, int index) const;
    const VtxStripGroup* stripGroup(const VtxMesh& mesh, int index) const;
    // How many strips of the group the game loads: all of them, or none when it refuses the group (0x640C0).
    int stripCount(const VtxStripGroup& group) const;
    const VtxStrip* strip(const VtxStripGroup& group, int index) const;
    const VtxVertex* vertices(const VtxStripGroup& group) const;
    const VtxIndex* indices(const VtxStripGroup& group) const;
    const VtxBoneStateChange* boneStateChanges(const VtxStrip& strip) const;

    // Checks the tree against the .mdl it belongs to: counts per body part, model, LOD and mesh, the vertex
    // links into the mesh, strip ranges inside their group and every index inside the group's vertices.
    std::string validate(const MdlView& mdl, VtxStats* stats) const;

    // Bytes the file occupies, found from its own offsets (LoadModel receives the data without a size).
    size_t extent() const;

private:
    bool fitsShortLayout(const MdlView& mdl) const;
    bool fitsShortLayout(const VtxMesh& mesh) const;

    ByteView bytes_;
    const VtxHeader* header_ = nullptr;
    int64_t groupBytes_ = sizeof(VtxStripGroup), stripBytes_ = sizeof(VtxStrip);
    bool checksStripFlags_ = false;
};

}   // namespace sr
