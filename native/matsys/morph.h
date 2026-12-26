// Hardware morphs: the flex data of a model is accumulated into a render target ("morph accumulator") that the
// model's vertex shader reads, which moves the flex work from the CPU to the GPU. GMod's materialsystem has two
// classes for it, both reached through interfaces other DLLs call (studiorender asks the manager for morphs and
// lists; the shader API reads the textures):
//
//   GmodMorph     6 slots, the stock CMorph (vtable RVA 0xB7F30): the SDK's Lock/AddMorph/Unlock plus three
//              GMod slots (the morph format, the list selection).
//   GmodMorphMgr  17 slots, the stock CMorphMgr (vtable RVA 0xB7F80).
//
// Slot order and behaviour are from the stock materialsystem.dll (sha256 2f26f006...e788). Slot 0 of the manager
// forwards to slot 65 of another object, a purpose not resolved; the names of slots 10, 11 and 13 of the manager
// are by observed behaviour only.
//
// The pass, as the stock code does it (CMorphMgr 0x426B0, 0x440B0; CMorph 0x45EF0, 0x42560):
//   1. AccumulateMorph draws one point per active flex weight (16 bytes, a MorphWeight_t) into _rt_MorphWeight, at the
//      tile of the morph's position in the list. A weight is active when its target exists and one of its four
//      floats is 0.001 or more in magnitude.
//   2. EndAccumulation clears _rt_MorphAccumulator and draws, for every morph of the list, one rectangle per run of
//      consecutive vertices of each active target into the morph's 256 by 256 tile. The pixel shader (stock
//      MorphAccumulate) reads the delta and the side/speed textures of the morph and the weight texture and adds
//      delta * blended weight, additively.
//
// This file holds the data side: what the morph stores and the pixels of its two textures, computed by Unlock on
// the CPU. The GPU side (render targets, textures, materials, the draws) is MorphHost's, implemented by the render
// backend (morph_renderer.h); everything it does runs on the thread that draws.
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <vector>

namespace g64ms {

// SDK MorphVertexInfo_t, 0x2C bytes: the stock Unlock sorts arrays of exactly this size.
struct MorphVertexInfo {
    int vertexId;
    int morphTargetId;
    float positionDelta[3];
    float normalDelta[3];
    float wrinkleDelta;
    float speed;   // 0 to 1
    float side;    // 0 to 1
};
static_assert(sizeof(MorphVertexInfo) == 0x2C);

// SDK MorphWeight_t: the controller weight, its delayed weight, the pair's weight and the pair's delayed weight.
struct MorphWeight {
    float current, delayed, pair, pairDelayed;
};
static_assert(sizeof(MorphWeight) == 16);

// SDK MorphFormatFlags_t, the bits CreateMorph is asked for.
enum MorphFormatBits : unsigned {
    kMorphPosition = 0x01,
    kMorphNormal = 0x02,
    kMorphWrinkle = 0x04,
    kMorphSpeed = 0x08,
    kMorphSide = 0x10,
};

class Morph;

// What one accumulation pass holds: up to four morphs. Layout (count at 0, pointers from 8) is the stock one.
struct MorphList {
    static constexpr int kMaxMorphs = 4;

    int count;
    Morph* morphs[kMaxMorphs];
};
static_assert(sizeof(MorphList) == 0x28);

class GmodMorph {
public:
    virtual void Lock(float floatToFixedScale = 1.0f) = 0;     // 0: drops the contents, starts a new set
    virtual void AddMorph(const MorphVertexInfo& info) = 0;    // 1
    virtual void Unlock() = 0;                                 // 2: sorts each target by vertex
    virtual void SetMorphFormat(int format) = 0;               // 3: MorphFormatBits, stored at +0x44
    // 4 (name inferred): works out where this morph sits in the accumulator for `list` and hands the five
    // integers the stock code sets as shader constants to MorphHost::setTileConstants.
    virtual void SelectInList(const MorphList& list) = 0;
    virtual int GetMorphFormat() = 0;                          // 5: the value of slot 3
};

class GmodMorphMgr {
public:
    virtual void ForwardUnresolved() = 0;                      // 0: slot 65 of the object in global 0x2108AB0
    virtual void AllocateTargets() = 0;                        // 1: _rt_MorphAccumulator and _rt_MorphWeight
    virtual void FreeTargets() = 0;                            // 2
    virtual void AllocateMaterials() = 0;                      // 3: the debug and weight materials
    virtual void FreeMaterials() = 0;                          // 4
    virtual void* AccumulatorTexture() = 0;                    // 5
    virtual void* WeightTexture() = 0;                         // 6
    virtual GmodMorph* CreateMorph() = 0;                         // 7
    virtual void DestroyMorph(GmodMorph* morph) = 0;              // 8
    virtual int MaxMorphsPerAccumulation() = 0;                // 9: 4
    virtual void BeginAccumulation(MorphList* list) = 0;       // 10 (name inferred: empties the list, sets up the pass)
    virtual void EndAccumulation(MorphList* list) = 0;         // 11 (name inferred: finishes the pass)
    virtual void AccumulateMorph(MorphList* list, GmodMorph* morph, int weightCount, const MorphWeight* weights) = 0;   // 12
    virtual void AdvanceFrame() = 0;                           // 13 (name inferred: increments a counter at +0x1C)
    virtual bool GetTexCoord(MorphList* list, float* uv, GmodMorph* morph, int index) = 0;   // 14
    virtual MorphList* CreateList() = 0;                       // 15
    virtual void DestroyList(MorphList* list) = 0;            // 16
};

// The five integers CMorph slot 4 sets (rendering parameters 1 to 5, in this order).
struct MorphTileConstants {
    int rowOffset;     // parameter 1: row * tile width
    int columnOffset;  // parameter 2: column * tile height
    int tileWidth;     // parameter 3
    int tileHeight;    // parameter 4: vertices per column of the tile
    int fieldCount;    // parameter 5: float4 fields per vertex in the accumulator (position and normal)
};

// The indices of the weights that draw something in one pass, per list position.
using MorphActiveTargets = std::array<std::vector<int>, MorphList::kMaxMorphs>;

// One run of consecutive vertices of one target inside one column of the accumulator tile; it draws as one rectangle.
struct MorphRun {
    int targetId;
    int targetSlot;      // index of the target in ascending id order; the block of its texels in the textures
    int column;          // vertex id / MorphTextures::rows
    int firstRow;        // vertex id % MorphTextures::rows
    int rowCount;
};

// What Unlock makes of the vertices: the pixels of the delta and the side/speed textures and the runs that draw them.
struct MorphTextures {
    static constexpr int kFields = 2;   // float4 per vertex in the accumulator: position and wrinkle, then normal

    int rows = 256;                     // vertices per column: the height of a target block and of the accumulator tile (kTileEdge or kTallTileRows)
    int deltaWidth = 0, height = 0;     // the side/speed texture has the same height and half the width
    int blockWidth = 0;                 // texels of one target block: kFields * columns
    int blocksPerRow = 0;
    std::vector<uint16_t> delta;        // RGBA16, unsigned: zero is 0x7FFF
    std::vector<uint8_t> sideSpeed;     // RGBA8: red side, green speed, 255 is 1
    std::vector<MorphRun> runs;         // ordered by target slot, then column, then row
    float deltaScale = 0.0f;            // the pixel shader's multiplier: 32768 / floatToFixedScale

    int sideSpeedWidth() const { return deltaWidth / kFields; }
    size_t bytes() const { return delta.size() * sizeof(uint16_t) + sideSpeed.size(); }
    // Texel of target slot `slot`, vertex `row` of column `column`, field `field`, as x and y in the delta texture.
    int texelX(int slot, int column, int field) const { return (slot % blocksPerRow) * blockWidth + kFields * column + field; }
    int texelY(int slot, int row) const { return (slot / blocksPerRow) * rows + row; }
};

// What the render side keeps for one morph (textures, material); owned by the morph, released by the host.
struct MorphGpuResources {
    virtual ~MorphGpuResources() = default;
};

class MorphManager;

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
    // A pass starts: saves what the draws change. It ends in endPass.
    virtual void beginPass(MorphList& list) = 0;
    // Draws the weights of `activeTargets` as points into the weight tile of list position `position`. False when the
    // draw could not be made (the morph is then left out of the list).
    virtual bool drawWeights(int position, Morph& morph, std::span<const MorphWeight> weights, std::span<const int> activeTargets) = 0;
    // Clears the accumulator and draws every morph of the list into its tile, then restores what beginPass saved.
    virtual void endPass(MorphList& list, const MorphActiveTargets& active) = 0;
    virtual void setTileConstants(const MorphTileConstants& constants) = 0;
    // Makes the render resources of a morph that will be drawn later; the first draw makes them otherwise.
    virtual void prepareMorph(Morph&) {}
    // The morph is going away or its data changed: its render resources are released.
    virtual void releaseMorph(Morph& morph) = 0;
    virtual void warn(const char* text) = 0;
};

class Morph final : public GmodMorph {
public:
    explicit Morph(MorphManager& manager) : manager_(manager) {}
    ~Morph();

    void Lock(float floatToFixedScale = 1.0f) override;
    void AddMorph(const MorphVertexInfo& info) override;
    void Unlock() override;
    void SetMorphFormat(int format) override { format_ = format; }
    void SelectInList(const MorphList& list) override;
    int GetMorphFormat() override { return format_; }

    bool locked() const { return locked_; }
    float floatToFixedScale() const { return scale_; }
    int format() const { return format_; }
    // One entry per morph target, vertices sorted by vertex id after Unlock.
    const std::map<int, std::vector<MorphVertexInfo>>& targets() const { return targets_; }
    const MorphTextures& textures() const { return textures_; }
    // Changes with every Unlock: render resources made from older data are stale.
    uint32_t revision() const { return revision_; }
    // Bytes of the two textures the morph's data makes.
    size_t textureBytes() const { return textures_.bytes(); }

    // The weights that draw: the target exists and one of the four floats is 0.001 or more in magnitude (stock 0x42D60).
    // At most one weight per target id; `weights` beyond the highest target id are ignored.
    void collectActiveTargets(std::span<const MorphWeight> weights, std::vector<int>& active) const;
    bool hasActiveTarget(std::span<const MorphWeight> weights) const;

    // Render resources, owned here and made and released by the host.
    std::unique_ptr<MorphGpuResources>& gpu() { return gpu_; }

private:
    void buildTextures();

    MorphManager& manager_;
    std::map<int, std::vector<MorphVertexInfo>> targets_;
    MorphTextures textures_;
    std::unique_ptr<MorphGpuResources> gpu_;
    float scale_ = 1.0f;
    int format_ = 0;
    bool locked_ = false;
    uint32_t revision_ = 0;
    size_t accountedBytes_ = 0;
};

class MorphManager final : public GmodMorphMgr {
public:
    static constexpr int kTileEdge = 256;
    static constexpr int kTilesPerRow = 2;
    static constexpr int kTallTileRows = kTileEdge * kTilesPerRow;   // a morph with more vertices than a tile holds takes two tiles, one below the other
    static constexpr int kWeightTileEdge = 32;
    static constexpr int kMaxTextureEdge = 4096;   // the longest side a morph's textures take; a wider layout wraps into rows of blocks

    explicit MorphManager(MorphHost& host) : host_(host) {}
    ~MorphManager();

    void ForwardUnresolved() override { host_.forwardUnresolved(); }
    void AllocateTargets() override;
    void FreeTargets() override;
    void AllocateMaterials() override;
    void FreeMaterials() override;
    void* AccumulatorTexture() override { return accumulator_; }
    void* WeightTexture() override { return weight_; }
    GmodMorph* CreateMorph() override { return new Morph(*this); }
    void DestroyMorph(GmodMorph* morph) override;
    int MaxMorphsPerAccumulation() override { return MorphList::kMaxMorphs; }
    void BeginAccumulation(MorphList* list) override;
    void EndAccumulation(MorphList* list) override;
    void AccumulateMorph(MorphList* list, GmodMorph* morph, int weightCount, const MorphWeight* weights) override;
    void AdvanceFrame() override { ++frame_; }
    bool GetTexCoord(MorphList* list, float* uv, GmodMorph* morph, int index) override;
    MorphList* CreateList() override { return new MorphList{}; }
    void DestroyList(MorphList* list) override { delete list; }

    // What AccumulateMorph does to the list: the morph joins at the next position when it has an active weight (and room).
    // The queued context calls it on the game thread with a list of its own, to answer GetMorphAccumulatorTexCoord there.
    static bool wouldJoin(const MorphList& list, const Morph& morph, std::span<const MorphWeight> weights);
    // Whether the accumulator has a tile left for `morph`. A tall morph has the list to itself.
    static bool hasRoom(const MorphList& list, const Morph& morph);

    MorphTileConstants tileConstantsFor(const MorphList& list, const Morph& morph) const;
    // The tile of list position `position`: origin of its rectangle in a render target of `tileEdge` pixels per side.
    static void tileOrigin(int position, int tileEdge, int& x, int& y);
    // Bytes of morph data and of both targets, for mat_reporthwmorphmemory.
    int hardwareMemoryBytes();
    int frame() const { return frame_; }
    MorphHost& host() { return host_; }
    void addTextureBytes(std::ptrdiff_t delta) { textureBytes_ += delta; }

private:
    MorphHost& host_;
    void* accumulator_ = nullptr;
    void* weight_ = nullptr;
    bool materialsCreated_ = false;
    int frame_ = 0;
    std::atomic<std::ptrdiff_t> textureBytes_{0};
    MorphActiveTargets active_;
};

}   // namespace g64ms
