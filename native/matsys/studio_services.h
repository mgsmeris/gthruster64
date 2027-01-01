// The renderer's part of the A2 services studiorender.dll records its draws through (sr/a2_api.h, docs/studiorender-rewrite.md 4.1):
// the ordered slots, the bind tokens, the frame data, and the geometry the draws use.
//
// A draw is one slot. The game thread reserves it in the frame buffer being recorded (a command that waits for the slot to be filled),
// prepares the material binds the draw needs (proxies run there), and a worker later records the draw's commands into the slot. The render
// thread reaches the slot in order, waits for it if it is not filled, and replays the commands on the render context (sr/context_stream.h).
// Everything the draw refers to lies in the frame buffer it was prepared in or is kept by it, until the frame has been executed.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "../sr/a2_connect.h"
#include "../sr/context_stream.h"
#include "../sr/depth_materials.h"
#include "../sr/stream_record.h"

#include "draw_run.h"
#include "far_impostors.h"
#include "occluded_props.h"
#include "queued_context.h"

namespace g64ms {

class MaterialDict;

class StudioServices final : public sr::RenderFront, public sr::GeometryService, private sr::StreamHost {
public:
    StudioServices();
    ~StudioServices();
    StudioServices(const StudioServices&) = delete;
    StudioServices& operator=(const StudioServices&) = delete;

    // The renderer has a render thread and the objects below exist: draws can be recorded into slots. Game thread.
    void attach(RenderQueue& queue, QueuedRenderContext& context, RenderContext& executor, MaterialDict& materials);
    void detach();

    // What the material system serves under sr::kStudioServicesName.
    sr::StudioServiceSet* serviceSet() { return &set_; }

    // sr::RenderFront
    sr::OrderedSlot reserveOrdered() override;
    sr::BindToken prepareBind(void* material, void* proxyData, bool tinted) override;
    bool readsModelMatrix(void* material) override;
    bool hasProxies(void* material) override;
    bool countsProxies(void* material) override;
    ProxyUse proxyUse(void* material) override;
    const std::atomic<uint32_t>* proxyChanges() override;
    void runProxies(void* material, void* proxyData) override;
    bool isTranslucent(void* material) override;
    void writeEyeVars(void* material, const sr::EyeVars& vars) override;
    void writeEyeGlint(void* material, sr::TextureHandle glint) override;
    bool takesGlint(void* material) override;
    bool holdsDrawState(void* material, const float* color, float alpha) override;
    void setLightmap(void* material, void* texture) override;
    void setShadowedMaterial(void* shadow, void* behind) override;
    void expectDraw(void* material) override;
    Ready ready(void* material, const float* color, float alpha, void* lightmap) override;
    void* depthMaterial(void* behind, int type) override;
    void leaveBound(void* material) override;
    bool modulate(void* material, const float* color, float alpha) override;
    float pixelWidthOfSphere(const float origin[3], float radius) override;
    void setAmbientCube(const sr::Vec4* ambientCube) override;
    void setLocalLights(int lightCount, const sr::LightDesc* lights) override;
    bool staticPropHidden(const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4], BoxOf of) override;
    bool drawsPastDepth(void* material) override;
    bool drawPropPicture(const sr::PropPicture& prop) override;
    void endPropPicture() override;
    void beginPropPass() override;
    void endPropPass() override;
    bool culls() override { return occluded_.culls(); }
    bool hidesLate() override { return occluded_.software().answersLate(); }
    bool drawsPictures() override { return FarImpostors::ready(); }
    bool materialLoading(void* material, bool start) override;
    void loadAhead(void* material) override;
    void* allocFrameData(size_t bytes, size_t alignment) override;
    uint64_t frameDataSerial() const override { return queue_ ? queue_->bufferSerial() + 1 : 0; }
    sr::SubStream* openSubStream(sr::OrderedSlot slot) override;
    void closeSubStream(sr::SubStream* stream) override;
    // With no renderer no frame is in flight: everything recorded has completed.
    // Counted from 1, as completedFrame is the number of frames executed: the frame being recorded is done when that reaches its number.
    uint64_t recordingFrame() const override { return queue_ ? queue_->frameNumber() + 1 : 0; }
    void finish() override { if (queue_) queue_->drain(); }
    uint64_t completedFrame() const override { return queue_ ? queue_->framesExecuted() : UINT64_MAX; }
    void setPendingFlush(void (*flush)(void* context), void* context) override;

    // sr::GeometryService
    sr::GeometryHandle createGeometry(const sr::GeometryDesc& desc, std::vector<uint8_t>&& blob) override;
    bool isResident(sr::GeometryHandle handle) const override;
    void releaseGeometry(sr::GeometryHandle handle) override;

private:
    struct BindRecord {
        Material* material;
        VarBlock* block;
        bool ownTint;      // the block's $color and $alpha hold for the draw: its proxies came after the modulation
    };
    struct Slot;
    class SlotStream;
    struct Geometry;
    struct SlotCommand {
        StudioServices* services;
        Slot* slot;
    };

    static void runSlot(void* executor, const void* payload);
public:
    // The weight of a slot command for the parallel draw runs (draw_run.h's SlotWeightFn).
    static SlotWeight slotWeight(const void* payload, bool wait);
private:
    static void releaseSlots(void* object);
    static void createGeometryOnRenderThread(void* executor, void* argument);
    static void destroyGeometryOnRenderThread(void* executor, void* argument);

    // sr::StreamHost, on the render thread
    void bind(IMatRenderContext& context, sr::BindToken token, const sr::DrawConstants& constants) override;
    void unbind(IMatRenderContext& context) override;
    void drawGeometry(IMatRenderContext& context, sr::GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                      const sr::ColorStream* colors, const sr::FlexDraw* flex) override;
    void groupDraws(bool on) override;
    IMaterial* glintMaterial() override { return glintMaterial_; }
    void uploadGlintImage(sr::TextureHandle texture, const uint8_t* image) override;

    RenderQueue* queue_ = nullptr;
    void (*pendingFlush_)(void*) = nullptr;   // the drawer's, called before the queue waits (sr::RenderFront::setPendingFlush)
    void* pendingFlushContext_ = nullptr;
    QueuedRenderContext* context_ = nullptr;
    sr::StudioServiceSet set_{this, this};
    Material* glintMaterial_ = nullptr;
    sr::DepthMaterials depth_;
    std::vector<const BindRecord*> propBinds_;  // game thread: of the prop whose picture is asked for, since the last slot was reserved
    OccludedProps occluded_;                    // game thread (shaderapi_occluded_props)
    FarImpostors impostors_;                    // game thread (gfx_far_impostors)
    // What setShadowedMaterial wrote last. The shadow's material holds a reference on `shown` until it has another change id or, uncached,
    // another shader state.
    struct Shadowed {
        uint64_t shadow = 0;                 // the serial of the shadow's material
        Material* shown = nullptr;           // null: the shadow is not cut
        uint32_t shownChange = 0;            // the change id of `shown`: the copies a draw reads were made at that
        uint32_t shadowChange = 0;           // and of the shadow's material after the write
        uint64_t shadowState = 0;            // its shader state
        uint64_t shadowValues = 0;           // counts the changes of that material that were not such a write
    } shadowed_;
    // The bind `asked` had before, if it is still what a new one would be: for a shadow that shows a mesh's material, and within a prop pass.
    bool heldBind(Material& asked, bool tinted, QueuedRenderContext::PreparedBind* prepared) const;
    bool leftShadowed(const Material& asked) const;    // whether `asked` is as setShadowedMaterial left it
    bool showsShadowed(const Material& asked) const { return shadowed_.shown && leftShadowed(asked); }
    // The bind of a shadow's material that shows the material of the mesh as it did before; null when it has to be made anew.
    VarBlock* heldShadow(const Material& shadow) const;
    void holdShadow(const Material& shadow, VarBlock& block);
    bool bindMissing_ = false;                  // since the last slot was reserved a material was not ready
    FarImpostors::Materials pendingMaterials() const;
public:
    // Nanoseconds the render thread has waited in total for the game thread to fill a model slot (idle, not busy).
    static uint64_t slotWaitNanoseconds() { return s_slotWaitNanoseconds.load(std::memory_order_relaxed); }
private:
    static std::atomic<uint64_t> s_slotWaitNanoseconds;
    // Game thread. A buffer keeps the slots reserved in it as one list, which comes back whole once the render thread has run them; the
    // slots keep the memory of their recordings, and are only looked at again when the next draw takes them.
    struct SlotList {
        StudioServices* owner;
        std::vector<std::unique_ptr<Slot>> slots;
    };
    std::vector<std::unique_ptr<Slot>> spareSlots_;
    std::vector<std::unique_ptr<SlotList>> spareLists_;
    SlotList* openList_ = nullptr;              // of the buffer `openListBuffer_`
    uint64_t openListBuffer_ = ~0ull;
    std::unique_ptr<Slot> takeSlot();
    // The record of a bind, in the frame data of the buffer being recorded, which then keeps the material and the block.
    BindRecord* recordBind(Material& material, VarBlock& block, bool ownTint);
    uint64_t propPass_ = 0;                     // game thread: counts the passes over static props
    bool inPropPass_ = false;

    // The bind of the slot being replayed and the variables it overrides, as copies for one bind: one set per thread of a parallel
    // draw run (draw_run.h), as their slots replay at the same time.
    struct BindScratch {
        std::vector<std::unique_ptr<class MaterialVar>> overrideVars;
        std::vector<IMaterialVar*> overrideParams;
        std::array<int, 6> overridePlaces{};     // where the variables a bind overrides were found last
        BindRecord* boundRecord = nullptr;
        // What the morph accumulator holds, until the slot ends: a later pass of the model draws the same flexes again.
        struct Accumulated {
            IMorph* morph;
            bool moves;                          // false: no weight of it draws, it has no tile
            std::vector<sr::FlexWeight> weights;
        };
        std::vector<Accumulated> accumulated;
        size_t accumulatedCount = 0;             // of `accumulated`, whose entries keep their memory
    };
    // Binds the morph of the geometry's range at `baseVertex` with its weights accumulated. False: the range is drawn unflexed.
    bool bindFlexes(RenderContext& context, sr::GeometryHandle handle, uint32_t baseVertex, const sr::FlexDraw& flex);
    std::array<BindScratch, kDrawSlots> scratch_;
    bool glintImageReported_ = false;
};

}   // namespace g64ms
