#include "far_impostors.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../render/occluder_pyramid.h"

#include "diag.h"
#include "frame_buffer.h"
#include "queued_context.h"
#include "render_queue.h"

extern "C" bool Sa12FarImpostorsReady();
extern "C" uint32_t Sa12FarImpostorResult(uint32_t tile);
extern "C" void Sa12DrawFarImpostors(const float view[16], const float projection[16], const impostor::Picture* pictures, uint32_t count);

namespace g64ms {

namespace {

// Serial (the default kind), so it never falls inside a parallel draw run.
struct PictureBatch {
    float view[16];
    float projection[16];
    const impostor::Picture* pictures;
    uint32_t count;
};

void runBatch(void*, const void* payload) {
    const auto* batch = static_cast<const PictureBatch*>(payload);
    Sa12DrawFarImpostors(batch->view, batch->projection, batch->pictures, batch->count);
}

}   // namespace

// ---- ImpostorTiles

ImpostorTiles::ImpostorTiles() : tilesUsed_(static_cast<size_t>(kBlocksAcross) * kBlocksAcross) {
    std::vector<uint32_t>& blocks = free_[kClasses - 1];
    for (int y = kBlocksAcross - 1; y >= 0; --y)
        for (int x = kBlocksAcross - 1; x >= 0; --x) blocks.push_back(static_cast<uint32_t>((y * impostor::AtlasCells + x) * kBlockCells));
}

int ImpostorTiles::classFor(int pixels) {
    for (int c = 0; c < kClasses; ++c)
        if (pixels * impostor::TexelsPerPixel <= impostor::CellTexels << c) return c;
    return -1;
}

uint32_t ImpostorTiles::blockOf(uint32_t tile) {
    const uint32_t x = tile % impostor::AtlasCells / kBlockCells, y = tile / impostor::AtlasCells / kBlockCells;
    return y * kBlocksAcross + x;
}

uint32_t ImpostorTiles::take(int tileClass) {
    std::vector<uint32_t>& tiles = free_[static_cast<size_t>(tileClass)];
    if (tiles.empty() && tileClass != kClasses - 1) {
        const uint32_t block = take(kClasses - 1);
        if (block == kNone) return kNone;
        const int step = 1 << tileClass;
        for (int y = kBlockCells - step; y >= 0; y -= step)
            for (int x = kBlockCells - step; x >= 0; x -= step) tiles.push_back(block + static_cast<uint32_t>(y * impostor::AtlasCells + x));
    }
    if (tiles.empty()) return kNone;
    const uint32_t tile = tiles.back();
    tiles.pop_back();
    if (tileClass != kClasses - 1) ++tilesUsed_[blockOf(tile)];
    return tile;
}

void ImpostorTiles::give(uint32_t tile, int tileClass) {
    std::vector<uint32_t>& tiles = free_[static_cast<size_t>(tileClass)];
    tiles.push_back(tile);
    if (tileClass == kClasses - 1) return;
    const uint32_t block = blockOf(tile);
    if (--tilesUsed_[block] != 0) return;
    // The last tile of a split block: the block is whole again.
    std::erase_if(tiles, [block](uint32_t t) { return blockOf(t) == block; });
    free_[kClasses - 1].push_back((block / kBlocksAcross * impostor::AtlasCells + block % kBlocksAcross) * kBlockCells);
}

// ---- FarImpostors

bool FarImpostors::ready() { return Sa12FarImpostorsReady(); }

bool FarImpostors::drawProp(RenderQueue& queue, QueuedRenderContext& context, const sr::PropPicture& prop) {
    propOpen_ = false;
    prop_ = nullptr;
    capture_ = {};
    if (!ready() || !context.recordsSceneView()) return false;
    propOpen_ = true;
    queue_ = &queue;
    if (queue.frameNumber() != frame_) beginFrame(queue.frameNumber());
    setView(context);

    Placement now;
    if (!place(prop, now)) return false;
    auto found = entries_.find(prop.identity);
    if (found == entries_.end()) {
        if (now.pixels > kEnterPixels) return false;
        found = entries_.emplace(prop.identity, Entry{}).first;
    }
    Entry& entry = found->second;
    entry.seenFrame = frame_;
    settle(entry);
    if (entry.state == Entry::State::Blocked && frame_ < entry.retryFrame) return false;

    const bool ready = entry.state == Entry::State::Ready;
    const Fit fits = ready ? fit(entry, prop, now) : Fit::Wrong;
    if (ready && entry.appearance != prop.appearance) entry.retryFrame = (std::max)(entry.retryFrame, entry.takenFrame + kSettleFrames);
    if (fits != Fit::Good && entry.state != Entry::State::Pending && startCapture(entry, prop, now)) {
        prop_ = &entry;
        ++counts_.models;
        return false;
    }
    if (fits == Fit::Wrong) {
        ++counts_.models;
        return false;
    }
    pictures_.push_back({entry.tile, entry.stamp});
    arm();
    ++counts_.pictures;
    propOpen_ = false;
    return true;
}

impostor::Capture FarImpostors::slotCapture(FrameBuffer& buffer, Materials materials) {
    if (!propOpen_ || materials == Materials::Unsuited) buffer.runBeforeDraw();
    if (!propOpen_ || !prop_) return {};
    Entry& entry = *prop_;
    prop_ = nullptr;
    if (materials == Materials::Plain) {
        arm();
        captured_ = true;
        ++counts_.captures;
        return capture_;
    }
    releaseTile(entry);
    entry.state = Entry::State::Empty;
    if (materials == Materials::Unsuited) {
        entry.state = Entry::State::Blocked;
        entry.retryFrame = frame_ + kLifeFrames;
        ++counts_.unsuited;
    }
    return {};
}

void FarImpostors::beginFrame(uint64_t frame) {
    frame_ = frame;
    capturesLeft_ = kCapturesPerFrame;
    if (frame % kForgetFrames == 0) releaseIdle(kForgetFrames, true);
    const auto now = std::chrono::steady_clock::now();
    if (now < nextReport_) return;
    if (nextReport_ != std::chrono::steady_clock::time_point{}) report();
    nextReport_ = now + kReportInterval;
}

void FarImpostors::setView(QueuedRenderContext& context) {
    const sa12::M4 &view = context.transforms().Top(sa12::Transforms::View), &projection = context.transforms().Top(sa12::Transforms::Projection);
    if (std::memcmp(view_, view.F(), sizeof view_) != 0 || std::memcmp(projection_, projection.F(), sizeof projection_) != 0) {
        flush();    // the pictures waiting are the other view's
        std::memcpy(view_, view.F(), sizeof view_);
        std::memcpy(projection_, projection.F(), sizeof projection_);
        std::memcpy(viewProjection_, sa12::Mul(view, projection).F(), sizeof viewProjection_);
        occlusion::EyeOf(view_, eye_);
        int x = 0, y = 0, width = 0, height = 0;
        context.GetViewport(x, y, width, height);
        screenWidth_ = static_cast<float>(width);
        screenHeight_ = static_cast<float>(height);
        focal_ = 0.5f * (std::max)(screenWidth_ * std::fabs(projection_[0]), screenHeight_ * std::fabs(projection_[5]));
    }
    tone_ = context.GetToneMappingScaleLinear().x;
    fog_.mode = context.GetFogMode();
    context.GetFogColor(fog_.colour);
    context.GetFogDistances(&fogStart_, &fogEnd_, nullptr);
    fogMax_ = context.GetFogMaxDensity();
}

FarImpostors::Fog FarImpostors::fogAt(float distance) const {
    Fog fog = fog_;
    if (fog.mode != MATERIAL_FOG_NONE && fogEnd_ > fogStart_) fog.amount = std::clamp((distance - fogStart_) / (fogEnd_ - fogStart_), 0.0f, std::clamp(fogMax_, 0.0f, 1.0f));
    return fog;
}

// False: too large on the screen for a picture, or not in front of the eye.
bool FarImpostors::place(const sr::PropPicture& prop, Placement& out) const {
    const auto& m = prop.modelToWorld;
    float radiusSquared = 0.0f;
    for (int i = 0; i < 3; ++i) {
        out.centre[i] = m[i][3];
        for (int k = 0; k < 3; ++k) {
            const float half = m[i][k] * 0.5f * (prop.boxMax[k] - prop.boxMin[k]);
            out.centre[i] += m[i][k] * 0.5f * (prop.boxMin[k] + prop.boxMax[k]);
            radiusSquared += half * half;
        }
    }
    const float radius = std::sqrt(radiusSquared);
    const auto clip = [this](const float p[3], int column) {
        return p[0] * viewProjection_[column] + p[1] * viewProjection_[4 + column] + p[2] * viewProjection_[8 + column] + viewProjection_[12 + column];
    };
    out.distance = clip(out.centre, 3);
    if (out.distance <= 2.0f * radius) return false;
    out.pixels = 2.0f * radius * focal_ / out.distance;
    if (out.pixels > kLeavePixels) return false;
    float rangeSquared = 0.0f;
    for (int i = 0; i < 3; ++i) rangeSquared += (out.centre[i] - eye_[i]) * (out.centre[i] - eye_[i]);
    out.range = std::sqrt(rangeSquared);
    out.fog = fogAt(out.distance);

    float low[2] = {1e9f, 1e9f}, high[2] = {-1e9f, -1e9f};
    for (int corner = 0; corner < 8; ++corner) {
        float p[3];
        for (int i = 0; i < 3; ++i) {
            p[i] = m[i][3];
            for (int k = 0; k < 3; ++k) p[i] += m[i][k] * (corner >> k & 1 ? prop.boxMax[k] : prop.boxMin[k]);
        }
        const float w = clip(p, 3);
        const float x = (clip(p, 0) / w + 1.0f) * 0.5f * screenWidth_, y = (1.0f - clip(p, 1) / w) * 0.5f * screenHeight_;
        low[0] = (std::min)(low[0], x);
        high[0] = (std::max)(high[0], x);
        low[1] = (std::min)(low[1], y);
        high[1] = (std::max)(high[1], y);
    }
    constexpr float kMargin = 1.0f;     // the shaders' half pixel offset and the jitter of the temporal methods
    out.left = static_cast<int>(std::floor(std::clamp(low[0], -1.0f, screenWidth_) - kMargin));
    out.top = static_cast<int>(std::floor(std::clamp(low[1], -1.0f, screenHeight_) - kMargin));
    const float right = std::ceil(high[0] + kMargin), bottom = std::ceil(high[1] + kMargin);
    out.onScreen = out.left >= 0 && out.top >= 0 && right <= screenWidth_ && bottom <= screenHeight_;
    if (!out.onScreen) return true;
    out.width = static_cast<int>(right) - out.left;
    out.height = static_cast<int>(bottom) - out.top;
    out.onScreen = ImpostorTiles::classFor((std::max)(out.width, out.height)) >= 0;
    return true;
}

// What the render thread has made of the entry's picture since.
void FarImpostors::settle(Entry& entry) {
    if (entry.state == Entry::State::Ready && Sa12FarImpostorResult(entry.tile) != entry.stamp) {
        releaseTile(entry);     // the atlas went with its device
        entry.state = Entry::State::Empty;
    }
    if (entry.state != Entry::State::Pending) return;
    const uint32_t result = Sa12FarImpostorResult(entry.tile);
    if (result == entry.stamp) {
        entry.state = Entry::State::Ready;
        entry.failures = 0;
    } else if (result == (entry.stamp | impostor::FailedBit) || frame_ - entry.takenFrame > kPendingFrames) {
        fail(entry);
    }
}

FarImpostors::Fit FarImpostors::fit(const Entry& entry, const sr::PropPicture& prop, const Placement& now) const {
    const float scale = now.pixels / entry.pixels;
    if (entry.appearance != prop.appearance || scale < kSmallestScale || scale > kLargestScale) return Fit::Wrong;
    if (entry.fog.mode != now.fog.mode || std::fabs(entry.fog.amount - now.fog.amount) > kLargestFogStep) return Fit::Wrong;
    for (int i = 0; i < 3; ++i)
        if (std::abs(entry.fog.colour[i] - now.fog.colour[i]) * now.fog.amount > kLargestFogStep * 255.0f) return Fit::Wrong;

    // An eye that moves sideways by s sees a point r in front of the picture's plane shift against it by r / range * s / range.
    float moved[3], along = 0.0f, movedSquared = 0.0f;
    for (int i = 0; i < 3; ++i) {
        moved[i] = eye_[i] - entry.eye[i];
        along += moved[i] * (now.centre[i] - eye_[i]) / now.range;
        movedSquared += moved[i] * moved[i];
    }
    const float sideways = std::sqrt((std::max)(movedSquared - along * along, 0.0f));
    const float shift = 0.5f * now.pixels * sideways / now.range;
    if (shift > kLargestShift) return Fit::Wrong;
    const float toneStep = entry.tone > 0.0f && tone_ > 0.0f ? (std::max)(entry.tone / tone_, tone_ / entry.tone) : 1.0f;
    const uint64_t life = kLifeFrames + prop.identity % kLifeFrames;     // pictures taken together are not renewed together
    return shift > kRenewShift || toneStep > kLargestToneStep || frame_ - entry.takenFrame > life ? Fit::Aging : Fit::Good;
}

bool FarImpostors::startCapture(Entry& entry, const sr::PropPicture& prop, const Placement& now) {
    if (capturesLeft_ == 0 || !now.onScreen || now.pixels > kEnterPixels || frame_ < entry.retryFrame) return false;
    const int tileClass = ImpostorTiles::classFor((std::max)(now.width, now.height));
    if (entry.tileClass != tileClass) {
        uint32_t tile = tiles_.take(tileClass);
        if (tile == ImpostorTiles::kNone && frame_ - evictedFrame_ >= kIdleFrames) {
            evictedFrame_ = frame_;
            releaseIdle(kIdleFrames, false);
            tile = tiles_.take(tileClass);
        }
        if (tile == ImpostorTiles::kNone) {
            ++counts_.full;
            return false;
        }
        releaseTile(entry);
        entry.tile = tile;
        entry.tileClass = static_cast<int8_t>(tileClass);
    }
    --capturesLeft_;
    lastStamp_ = lastStamp_ % (impostor::FailedBit - 1) + 1;
    entry.state = Entry::State::Pending;
    entry.stamp = lastStamp_;
    entry.takenFrame = frame_;
    entry.appearance = prop.appearance;
    std::copy_n(eye_, 3, entry.eye);
    entry.pixels = now.pixels;
    entry.tone = tone_;
    entry.fog = now.fog;
    capture_ = {entry.stamp, entry.tile, static_cast<int16_t>(now.left), static_cast<int16_t>(now.top), static_cast<int16_t>(now.width),
                static_cast<int16_t>(now.height), now.distance};
    return true;
}

void FarImpostors::fail(Entry& entry) {
    constexpr uint8_t kMostDoublings = 8;
    releaseTile(entry);
    entry.state = Entry::State::Empty;
    entry.retryFrame = frame_ + (kRetryFrames << entry.failures);
    entry.failures = (std::min<uint8_t>)(entry.failures + 1, kMostDoublings);
    ++counts_.failures;
}

void FarImpostors::releaseTile(Entry& entry) {
    if (entry.tileClass < 0) return;
    tiles_.give(entry.tile, entry.tileClass);
    entry.tileClass = -1;
    entry.tile = ImpostorTiles::kNone;
}

// Gives back the tiles of the props not drawn for `unseenFrames` (long enough that no recorded frame still shows them).
void FarImpostors::releaseIdle(uint64_t unseenFrames, bool forget) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        Entry& entry = it->second;
        if (frame_ - entry.seenFrame < unseenFrames) {
            ++it;
            continue;
        }
        releaseTile(entry);
        if (entry.state != Entry::State::Blocked) entry.state = Entry::State::Empty;
        it = forget ? entries_.erase(it) : std::next(it);
    }
}

void FarImpostors::arm() {
    if (armed_) return;
    armed_ = true;
    queue_->recording().setBeforeDraw(&beforeDraw, this);
}

void FarImpostors::beforeDraw(void* self) {
    auto& impostors = *static_cast<FarImpostors*>(self);
    impostors.armed_ = false;
    impostors.flush();
}

void FarImpostors::flush() {
    if (pictures_.empty() && !captured_) return;
    FrameBuffer& buffer = queue_->recording();
    buffer.setBeforeDraw(nullptr, nullptr);
    armed_ = false;
    captured_ = false;
    auto* pictures = static_cast<impostor::Picture*>(buffer.allocateData(pictures_.size() * sizeof(impostor::Picture)));
    std::copy(pictures_.begin(), pictures_.end(), pictures);
    auto* batch = buffer.append<PictureBatch>(&runBatch);
    std::memcpy(batch->view, view_, sizeof batch->view);
    std::memcpy(batch->projection, projection_, sizeof batch->projection);
    batch->pictures = pictures;
    batch->count = static_cast<uint32_t>(pictures_.size());
    pictures_.clear();
}

void FarImpostors::report() {
    const Counts& c = counts_;
    if (c.pictures + c.models != 0) {
        Note("far impostors in the last 10 s: %llu props drawn as pictures, %llu far props as models; %llu pictures taken, %llu failed, %llu props with "
             "unsuited materials, %llu times no room in the atlas; %zu props known",
             (unsigned long long)c.pictures, (unsigned long long)c.models, (unsigned long long)c.captures, (unsigned long long)c.failures,
             (unsigned long long)c.unsuited, (unsigned long long)c.full, entries_.size());
    }
    counts_ = Counts{};
}

}   // namespace g64ms
