// Hardware morphs: the flex data of a model is accumulated into a render target ("morph accumulator") that the
// model's vertex shader reads, which moves the flex work from the CPU to the GPU. GMod's materialsystem has two
// classes for it, both reached through interfaces other DLLs call (studiorender asks the manager for morphs and
// lists; the shader API reads the textures):
//
//   IMorph     6 slots, the stock CMorph (vtable RVA 0xB7F30): the SDK's Lock/AddMorph/Unlock plus three
//              GMod slots for the accumulator position.
//   IMorphMgr  17 slots, the stock CMorphMgr (vtable RVA 0xB7F80).
//
// Slot order and behaviour are from the stock materialsystem.dll (sha256 2f26f006...e788). Slot 0 of the manager
// forwards to slot 65 of another object, a purpose not resolved; the names of slots 3 and 4 of IMorph and 10, 11
// and 13 of the manager are by observed behaviour only and marked below. The drawing itself (the accumulation
// pass and the materials it uses) belongs to the render backend and is reached through MorphHost.
#pragma once
#include <cstdint>
#include <map>
#include <vector>

namespace g64ms {

// SDK MorphVertexInfo_t, 0x2C bytes: the stock Unlock sorts arrays of exactly this size.
struct MorphVertexInfo {
    int vertexId;
    int morphTargetId;
    float positionDelta[3];
    float normalDelta[3];
    float wrinkleDelta;
    float speed;
    float side;
};
static_assert(sizeof(MorphVertexInfo) == 0x2C);

class Morph;

// What one accumulation pass holds: up to four morphs. Layout (count at 0, pointers from 8) is the stock one.
struct MorphList {
    static constexpr int kMaxMorphs = 4;

    int count;
    Morph* morphs[kMaxMorphs];
};
static_assert(sizeof(MorphList) == 0x28);

class IMorph {
public:
    virtual void Lock(float floatToFixedScale = 1.0f) = 0;     // 0: drops the contents, starts a new set
    virtual void AddMorph(const MorphVertexInfo& info) = 0;    // 1
    virtual void Unlock() = 0;                                 // 2: sorts each target by vertex
    virtual void SetAccumulatorSlot(int slot) = 0;             // 3 (name inferred: stores the int at +0x44)
    // 4 (name inferred): works out where this morph sits in the accumulator for `list` and hands the five
    // integers the stock code sets as shader constants to MorphHost::setTileConstants.
    virtual void SelectInList(const MorphList& list) = 0;
    virtual int GetAccumulatorSlot() = 0;                      // 5
};

class IMorphMgr {
public:
    virtual void ForwardUnresolved() = 0;                      // 0: slot 65 of the object in global 0x2108AB0
    virtual void AllocateTargets() = 0;                        // 1: _rt_MorphAccumulator and _rt_MorphWeight
    virtual void FreeTargets() = 0;                            // 2
    virtual void AllocateMaterials() = 0;                      // 3: the debug and weight materials
    virtual void FreeMaterials() = 0;                          // 4
    virtual void* AccumulatorTexture() = 0;                    // 5
    virtual void* WeightTexture() = 0;                         // 6
    virtual IMorph* CreateMorph() = 0;                         // 7
    virtual void DestroyMorph(IMorph* morph) = 0;              // 8
    virtual int MaxMorphsPerAccumulation() = 0;                // 9: 4
    virtual void BeginAccumulation(MorphList* list) = 0;       // 10 (name inferred: empties the list, sets up the pass)
    virtual void EndAccumulation(MorphList* list) = 0;         // 11 (name inferred: finishes the pass)
    virtual void AccumulateMorph(MorphList* list, IMorph* morph, int weightSet) = 0;   // 12
    virtual void AdvanceFrame() = 0;                           // 13 (name inferred: increments a counter at +0x1C)
    virtual bool GetTexCoord(MorphList* list, float* uv, IMorph* morph, int index) = 0;   // 14
    virtual MorphList* CreateList() = 0;                       // 15
    virtual void DestroyList(MorphList* list) = 0;             // 16
};

// The five integers CMorph slot 4 sets (constants 1 to 5, in this order).
struct MorphTileConstants {
    int rowOffset;     // constant 1: row * tile width
    int columnOffset;  // constant 2: column * tile height
    int tileWidth;     // constant 3
    int tileHeight;    // constant 4
    int tilesPerRow;   // constant 5
};

class MorphHost {
public:
    virtual ~MorphHost() = default;
    virtual void* createRenderTarget(const char* name, int width, int height) = 0;
    virtual void destroyRenderTarget(void* target) = 0;
    virtual int textureWidth(void* target) = 0;
    virtual int textureHeight(void* target) = 0;
    virtual int textureBytes(void* target) = 0;
    virtual bool createMaterials() = 0;
    virtual void destroyMaterials() = 0;
    virtual void forwardUnresolved() = 0;
    virtual void beginPass(MorphList& list) = 0;
    virtual void endPass(MorphList& list) = 0;
    // Draws `morph` into its tile; false when it has nothing to draw (it is then left out of the list).
    virtual bool accumulate(const MorphList& list, Morph& morph, int weightSet) = 0;
    virtual void setTileConstants(const MorphTileConstants& constants) = 0;
    virtual void warn(const char* text) = 0;
};

class MorphManager;

class Morph final : public IMorph {
public:
    explicit Morph(MorphManager& manager) : manager_(manager) {}
    ~Morph();

    void Lock(float floatToFixedScale = 1.0f) override;
    void AddMorph(const MorphVertexInfo& info) override;
    void Unlock() override;
    void SetAccumulatorSlot(int slot) override { slot_ = slot; }
    void SelectInList(const MorphList& list) override;
    int GetAccumulatorSlot() override { return slot_; }

    bool locked() const { return locked_; }
    float floatToFixedScale() const { return scale_; }
    // One entry per morph target, vertices sorted by vertex id after Unlock.
    const std::map<int, std::vector<MorphVertexInfo>>& targets() const { return targets_; }
    size_t vertexBytes() const;

private:
    MorphManager& manager_;
    std::map<int, std::vector<MorphVertexInfo>> targets_;
    float scale_ = 1.0f;
    bool locked_ = false;
    int slot_ = 0;
    size_t accountedBytes_ = 0;
};

class MorphManager final : public IMorphMgr {
public:
    static constexpr int kTileEdge = 256;
    static constexpr int kTilesPerRow = 2;
    static constexpr int kWeightTileEdge = 32;

    explicit MorphManager(MorphHost& host) : host_(host) {}
    ~MorphManager();

    void ForwardUnresolved() override { host_.forwardUnresolved(); }
    void AllocateTargets() override;
    void FreeTargets() override;
    void AllocateMaterials() override;
    void FreeMaterials() override;
    void* AccumulatorTexture() override { return accumulator_; }
    void* WeightTexture() override { return weight_; }
    IMorph* CreateMorph() override { return new Morph(*this); }
    void DestroyMorph(IMorph* morph) override;
    int MaxMorphsPerAccumulation() override { return MorphList::kMaxMorphs; }
    void BeginAccumulation(MorphList* list) override;
    void EndAccumulation(MorphList* list) override;
    void AccumulateMorph(MorphList* list, IMorph* morph, int weightSet) override;
    void AdvanceFrame() override { ++frame_; }
    bool GetTexCoord(MorphList* list, float* uv, IMorph* morph, int index) override;
    MorphList* CreateList() override { return new MorphList{}; }
    void DestroyList(MorphList* list) override { delete list; }

    MorphTileConstants tileConstantsFor(const MorphList& list, const Morph& morph) const;
    // Bytes of morph data and of both targets, for mat_reporthwmorphmemory.
    int hardwareMemoryBytes();
    int frame() const { return frame_; }
    MorphHost& host() { return host_; }
    void addVertexBytes(std::ptrdiff_t delta) { vertexBytes_ += delta; }

private:
    MorphHost& host_;
    void* accumulator_ = nullptr;
    void* weight_ = nullptr;
    bool materialsCreated_ = false;
    int frame_ = 0;
    std::ptrdiff_t vertexBytes_ = 0;
};

}   // namespace g64ms
