// What a material keeps of its shader's state snapshots. The shader's shadow pass (DrawElements with a shadow object)
// produces one snapshot per pass; the result depends on the modulation flags the shader asks for, so a material has
// one group per flag value, taken the first time that value is drawn. The stock system takes them at precache with
// groups 0..15 (CShaderSystem::TakeSnapshot, materialsystem.dll 0x4B3B0: at most 4 passes per group).
#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "gmod/imaterial.h"

class CBasePerMaterialContextData;

namespace g64ms {

constexpr int kMaxPassesPerGroup = 4;
constexpr int kModulationGroupCount = 32;
using SnapshotId = int16_t;

enum RenderStateFlags : uint32_t {
    kStateTranslucent = 1u << 0,
    kStateNeedsFullFrameBuffer = 1u << 1,
    kStateNeedsPowerOfTwoFrameBuffer = 1u << 2,
    kStateAlphaTested = 1u << 3,   // and not translucent
};

struct SnapshotGroup {
    bool built = false;
    uint8_t passCount = 0;
    std::array<SnapshotId, kMaxPassesPerGroup> snapshots{};
    CBasePerMaterialContextData* contextData = nullptr;   // the shader's per-material draw cache
    uint32_t contextChangeId = 0;                          // the material's change id contextData was last drawn with
    std::vector<ITexture*> contextTextures;                // what the draw that built contextData bound (ShaderSystem::drawMesh)
};

struct ShaderRenderState {
    uint32_t flags = 0;
    VertexFormat_t vertexFormat = 0;
    bool skins = false;   // the shader skins although the material does not say so (kSkinsWhenFlexed)
    std::array<SnapshotGroup, kModulationGroupCount> groups;
};

}   // namespace g64ms
