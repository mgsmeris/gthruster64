// What a material keeps of its shader's state snapshots. The shader's shadow pass (DrawElements with a shadow object)
// produces one snapshot per pass; the result depends on the modulation flags the shader asks for, so a material has
// one group per flag value, taken the first time that value is drawn. The stock system takes them at precache with
// groups 0..15 (CShaderSystem::TakeSnapshot, materialsystem.dll 0x4B3B0: at most 4 passes per group).
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "gmod/imaterial.h"

class CBasePerMaterialContextData;

namespace g64ms {

class IShader;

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
    IShader* shader = nullptr;   // the one that took the snapshots and draws with them: the material may have another by then
    uint32_t flags = 0;
    VertexFormat_t vertexFormat = 0;
    bool skins = false;   // the shader skins although the material does not say so (kSkinsWhenFlexed)
    std::array<SnapshotGroup, kModulationGroupCount> groups;
};

// The state a material has now. The thread that owns the material changes it, while the render thread may ask what it is. A recorded draw
// has a reference of its own (VarBlock), so a state that is replaced lives until the last draw recorded with it has gone.
class RenderStateHolder {
public:
    ShaderRenderState* get() const { return now_.load(std::memory_order_acquire); }
    ShaderRenderState* operator->() const { return get(); }
    explicit operator bool() const { return get() != nullptr; }
    const std::shared_ptr<ShaderRenderState>& share() const { return owner_; }
    // Another number after every change, and never one that was used before (an address may be: a new state can get a freed one's).
    uint64_t serial() const { return serial_.load(std::memory_order_relaxed); }
    void set(std::shared_ptr<ShaderRenderState> state) {
        serial_.store(lastSerial_.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        now_.store(state.get(), std::memory_order_release);
        owner_.swap(state);
    }
    void reset() { set(nullptr); }
    void swap(RenderStateHolder& other) {
        std::shared_ptr<ShaderRenderState> mine = owner_;
        set(other.owner_);
        other.set(std::move(mine));
    }

private:
    std::shared_ptr<ShaderRenderState> owner_;
    std::atomic<ShaderRenderState*> now_{nullptr};
    std::atomic<uint64_t> serial_{0};
    static inline std::atomic<uint64_t> lastSerial_{0};
};

// What a recorded draw reads of its material instead of the material's own: the copies of its variables, the change id they had and the
// shader state of that moment. Without params the material's own are read.
struct DrawValues {
    IMaterialVar** params = nullptr;
    uint32_t changeId = 0;
    ShaderRenderState* state = nullptr;
};

}   // namespace g64ms
