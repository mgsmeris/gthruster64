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

struct GeometryDesc {
    VertexLayout layout;
    uint32_t vertexCount = 0, indexCount = 0;
    size_t indexOffset = 0;          // byte offset of the 16-bit indices in the blob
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
    virtual MaterialInfo findMaterial(const char* path) = 0;
    // Looks `path` up again with complaints on (stock's FindMaterial with its complain flag and the prefix text), so the
    // material system prints its missing-material warning once per directory the model searched.
    virtual void reportMissing(const char* path, const char* prefix) = 0;
};

}   // namespace sr
