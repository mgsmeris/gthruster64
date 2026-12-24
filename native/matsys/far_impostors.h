// Impostors of far static props (gfx_far_impostors, docs/impostors.md), the material system's part, on the game thread: which prop
// is drawn as its picture, which gets a new one, and which tile of the renderer's atlas holds it. Owned by the studio services.
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "../render/far_impostor.h"
#include "../sr/a2_api.h"

namespace g64ms {

class FrameBuffer;
class QueuedRenderContext;
class RenderQueue;

// The atlas's square tiles of 16, 32 and 64 texels, by class 0, 1 and 2. A tile is named by its first cell (impostor::CellTexels).
class ImpostorTiles {
public:
    static constexpr int kClasses = 3;
    static constexpr uint32_t kNone = ~0u;

    ImpostorTiles();
    // The class whose tiles hold `pixels` screen pixels a side, or -1.
    static int classFor(int pixels);
    uint32_t take(int tileClass);       // kNone when the atlas is full
    void give(uint32_t tile, int tileClass);

private:
    static constexpr int kBlockCells = 1 << (kClasses - 1), kBlocksAcross = impostor::AtlasCells / kBlockCells;
    static uint32_t blockOf(uint32_t tile);

    std::array<std::vector<uint32_t>, kClasses> free_;
    std::vector<uint8_t> tilesUsed_;    // of each block that is split
};

class FarImpostors {
public:
    // What a prop's materials allow, known once its binds are prepared.
    enum class Materials { Plain, NotReady, Unsuited };

    // Starts a static prop's model pass. True: it is drawn as its picture and needs no slot. False: the caller draws the model, takes
    // slotCapture for its slot, and calls endProp.
    // Whether pictures are on and their atlas is made: drawProp answers false otherwise.
    static bool ready();
    bool drawProp(RenderQueue& queue, QueuedRenderContext& context, const sr::PropPicture& prop);
    void endProp() { propOpen_ = false; }
    bool propOpen() const { return propOpen_; }
    // Before a model's slot goes into `buffer`: the picture its draws are to be taken for as well (stamp 0: none). The pictures
    // waiting to be drawn go first unless the slot is an opaque prop's, whose order among them does not matter.
    impostor::Capture slotCapture(FrameBuffer& buffer, Materials materials);

private:
    static constexpr std::chrono::seconds kReportInterval{10};
    // The size (pixels, of the prop's bounding sphere) under which a prop gets a picture, and above which it is a model again.
    static constexpr float kEnterPixels = 28.0f, kLeavePixels = 32.0f;
    // How far (pixels) the prop's nearest or farthest point may lie from where the picture shows it: a new picture is asked for past
    // the first, the model is drawn past the second.
    static constexpr float kRenewShift = 0.5f, kLargestShift = 1.0f;
    static constexpr float kSmallestScale = 0.7f, kLargestScale = 1.4f;     // the prop's size now over its size in the picture
    static constexpr float kLargestFogStep = 0.02f, kLargestToneStep = 1.25f;
    static constexpr int kCapturesPerFrame = 24;
    static constexpr uint64_t kPendingFrames = 30, kRetryFrames = 8, kSettleFrames = 60, kLifeFrames = 1200, kIdleFrames = 60, kForgetFrames = 600;

    struct Fog {
        float amount = 0.0f;
        uint8_t colour[3] = {};
        int mode = 0;
    };
    // The prop as the current view sees it.
    struct Placement {
        float centre[3];
        float distance = 0.0f;                              // along the view direction
        float range = 0.0f;                                 // from the eye
        float pixels = 0.0f;
        int left = 0, top = 0, width = 0, height = 0;       // on the screen
        bool onScreen = false;                              // wholly, and small enough for a tile
        Fog fog;
    };
    struct Entry {
        enum class State : uint8_t { Empty, Pending, Ready, Blocked };
        State state = State::Empty;
        uint8_t failures = 0;
        int8_t tileClass = -1;
        uint32_t tile = ImpostorTiles::kNone, stamp = 0;
        uint64_t appearance = 0;
        uint64_t takenFrame = 0, seenFrame = 0, retryFrame = 0;
        float eye[3] = {};
        float pixels = 0.0f, tone = 1.0f;
        Fog fog;
    };
    enum class Fit { Good, Aging, Wrong };
    struct Counts {
        uint64_t pictures = 0, models = 0, captures = 0, failures = 0, unsuited = 0, full = 0;
    };

    static void beforeDraw(void* self);
    void beginFrame(uint64_t frame);
    void setView(QueuedRenderContext& context);
    void flush();
    void arm();
    bool place(const sr::PropPicture& prop, Placement& out) const;
    Fog fogAt(float distance) const;
    void settle(Entry& entry);
    Fit fit(const Entry& entry, const sr::PropPicture& prop, const Placement& now) const;
    bool startCapture(Entry& entry, const sr::PropPicture& prop, const Placement& now);
    void fail(Entry& entry);
    void releaseTile(Entry& entry);
    void releaseIdle(uint64_t unseenFrames, bool forget);
    void report();

    RenderQueue* queue_ = nullptr;
    uint64_t frame_ = ~0ull;
    std::unordered_map<uint64_t, Entry> entries_;
    ImpostorTiles tiles_;
    uint32_t lastStamp_ = 0;
    int capturesLeft_ = 0;
    uint64_t evictedFrame_ = 0;

    // the view the props are placed in
    float view_[16] = {}, projection_[16] = {}, viewProjection_[16] = {};
    float eye_[3] = {};
    float focal_ = 0.0f, screenWidth_ = 0.0f, screenHeight_ = 0.0f, tone_ = 1.0f;
    float fogStart_ = 0.0f, fogEnd_ = 0.0f, fogMax_ = 0.0f;
    Fog fog_;

    // the prop being drawn
    bool propOpen_ = false;
    Entry* prop_ = nullptr;
    impostor::Capture capture_;

    // waiting for the next command that draws
    std::vector<impostor::Picture> pictures_;
    bool captured_ = false, armed_ = false;

    Counts counts_;
    std::chrono::steady_clock::time_point nextReport_{};
};

}   // namespace g64ms
