// What the studiorender build needs from the material system (docs/studiorender-rewrite.md 4.1, X5, and 4.2).
//
// These are the interfaces A2's extension `G64MaterialSystem001` has to provide; A2 is written in parallel, so the
// build is written against them and the tests use the fakes of sr_fake_geometry.h. The real implementations map
// onto A2 as follows: GeometryService is CreateGeometry / IsResident / ReleaseGeometry (any thread; the blob is
// moved in; creation goes through the render thread's service mailbox; release is deferred past the frames that
// might still draw it), MaterialSource is FindMaterial plus the IMaterial getters (game thread only).
#pragma once
#include "model_pack.h"

#include <cstdint>
#include <vector>

namespace sr {

using GeometryHandle = uint64_t;
constexpr GeometryHandle kNoGeometry = 0;

// One vertex of a flex target: what the target adds to the vertex at full weight (the flex's own scale is already applied).
struct FlexVertex {
    uint32_t vertex;                 // counted from the first vertex of the range the morph belongs to
    uint16_t target;                 // the model's flex record: the index into the weights a draw hands over
    uint8_t speed, side;             // 0 to 255 as the model stores them
    float position[3], normal[3];
    float wrinkle;
};

// The flex data of one range of a geometry, for the GPU to accumulate: the vertices of the range that some flex of its group moves. A range
// is drawn with the base vertex `baseVertex`, and its vertex ids (the ids the morph's vertices carry) count from there.
struct RangeMorph {
    uint32_t group = 0;              // the group's index in its LOD, the number the draw's flex weights name
    uint32_t baseVertex = 0;
    uint32_t firstTarget = 0;        // the lowest and one past the highest target of its vertices. The morph numbers its targets from the lowest: the
    uint32_t endTarget = 0;          // weight texture holds 2048, and a model with many flexed meshes has more flex records than that
    bool wrinkle = false;            // some target carries a wrinkle delta
    float fixedScale = 1.0f;         // the morph's float-to-fixed scale: the largest delta stays inside the 16-bit range
    std::vector<FlexVertex> vertices;
};

struct GeometryDesc {
    VertexLayout layout;
    uint32_t vertexCount = 0, indexCount = 0;
    size_t indexOffset = 0;          // byte offset of the 16-bit indices in the blob
    std::vector<RangeMorph> morphs;  // the ranges of flexed groups
    bool nearest = false;            // the level of detail of a model that is near: its morphs are made ready when it loads. They are large, some
                                     // megabytes for a face, and most models are never drawn in the other levels
};

class GeometryService {
public:
    virtual ~GeometryService() = default;
    virtual GeometryHandle createGeometry(const GeometryDesc& desc, std::vector<uint8_t>&& blob) = 0;
    virtual bool isResident(GeometryHandle handle) const = 0;
    virtual void releaseGeometry(GeometryHandle handle) = 0;
};

// What the build keeps of one material (read once, at publish time, so draw jobs never ask a material).
struct MaterialInfo {
    void* material = nullptr;
    VertexFormat vertexFormat = 0;   // IMaterial::GetVertexFormat
    bool isError = false;            // IMaterial::IsErrorMaterial
    bool translucent = false;        // IMaterial::IsTranslucent: which pass of STUDIORENDER_DRAW_OPAQUE_ONLY / TRANSLUCENT_ONLY draws it
    bool noDecal = false;            // MATERIAL_VAR_NO_DECAL: decals are not projected onto meshes that use it
    bool mouthShader = false;        // $clientShader names MouthShader (stock's pMaterialFlags bit)
    bool usesEnvCubemap = false;     // sets STUDIOHDR_FLAGS_USES_ENV_CUBEMAP (0x2) on the model header
    bool usesFrameBuffer = false;    // ... USES_FB_TEXTURE (0x20)
    bool usesBumpmap = false;        // ... USES_BUMPMAPPING (0x80): a $bumpmap texture, or $phong
};

class MaterialSource {
public:
    virtual ~MaterialSource() = default;
    // Waits for the material's load.
    virtual MaterialInfo findMaterial(const char* path) = 0;
    // Only `material` and `isError` of the same, for a caller that needs no more yet or asks findMaterial later: starts the load, and waits
    // for it only when what a later call finds depends on it.
    virtual MaterialInfo locateMaterial(const char* path) { return findMaterial(path); }
    // The same in steps, for a caller that must not wait: the object, whether its load is still running (`start`: one that has none is
    // started), and what findMaterial says of it once it is not. A source that answers lookUp with null loads inside findMaterial.
    virtual void* lookUp(const char* path) { (void)path; return nullptr; }
    virtual bool loading(void* material, bool start) { (void)material; (void)start; return false; }
    virtual MaterialInfo describe(void* material) { (void)material; return {}; }
    // Keeps a material whose pointer is held from one frame to the next.
    virtual void retain(void* material) { (void)material; }
    virtual void release(void* material) { (void)material; }
    // Looks `path` up again with complaints on (stock's FindMaterial with its complain flag and the prefix text), so the
    // material system prints its missing-material warning once per directory the model searched.
    virtual void reportMissing(const char* path, const char* prefix) = 0;
};

}   // namespace sr
