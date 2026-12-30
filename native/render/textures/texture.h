// Streaming textures: a file texture is created at once and filled in by jobs, mip by mip, while
// draws use a stand-in; procedural textures and render targets are created whole.
//
//   New --header job--> HeaderRead --tail job--> LowMips --mip jobs--> Partial --> Full
//                                                   \--> Failed (the error stand-in, logged once)
//
// Threads. The game thread creates textures, releases them, calls beginFrame()/pump() and reads
// views. Jobs (g64core scheduler) read files, convert and upload; they touch only the texture
// their job belongs to. The renderer calls Texture::view() and markBound() from whichever thread
// records or executes draws: both are lock-free.
#pragma once
#include "../../core/g64core.h"
#include "byte_source.h"
#include "gpu_upload.h"
#include "vtf_file.h"

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace g64tex {

class TextureSystem;

enum class TextureState : uint8_t { New, HeaderRead, LowMips, Partial, Full, Failed };

enum class TextureKind : uint8_t { File, Procedural, RenderTarget };

enum class StandInKind : uint8_t { Texture2D, Cube, Volume, Normal, Error, Count };

// What a draw binds. `gpu` is null only while the file's header is unread, when the type of the
// texture is not known yet: the renderer then uses the stand-in of its sampler's type.
struct TextureView {
    const GpuTexture* gpu = nullptr;
    uint32_t firstMip = 0;     // most detailed resident mip of `gpu`
    uint32_t version = 0;      // changes whenever the view's contents change: rewrite the descriptor then
    bool standIn = true;
};

// The numbers RenderTargetSizeMode_t and MaterialRenderTargetDepth_t use in the game's headers.
enum class RenderTargetSize : int {
    NoChange, Default, Picmip, Hdr, FullFrameBuffer, Offscreen, FullFrameBufferRoundedUp, ReplayScreenshot, Literal, LiteralPicmip
};
enum class RenderTargetDepth : int { Shared, Separate, None, Only };

// What becomes of a name a render target is asked for with: a new texture, the target that is there as it is but emptied, the texture
// that is there with other contents, or nothing, because another kind of texture has the name.
enum class RenderTargetUse { Make, Empty, Redefine, Refuse };

struct RenderTargetDesc {
    int width = 0, height = 0;
    RenderTargetSize sizeMode = RenderTargetSize::Default;
    ImageFormat format = ImageFormat::Rgba8888;
    RenderTargetDepth depth = RenderTargetDepth::Shared;
    uint32_t textureFlags = VtfFlag::ClampS | VtfFlag::ClampT;
    uint32_t renderTargetFlags = 0;
};

// Size a render target takes for the back buffer's size and the picmip.
void ResolveRenderTargetSize(const RenderTargetDesc& desc, int backWidth, int backHeight, int picmip, int& width, int& height);

struct TextureProps {
    uint32_t mappingWidth = 0, mappingHeight = 0, mappingDepth = 1;   // the file's size, or the size asked for
    uint32_t actualWidth = 0, actualHeight = 0, actualDepth = 1;      // the size of the largest mip held
    uint32_t frames = 1;
    uint32_t mips = 1;               // levels of the GPU texture
    uint32_t baseMip = 0;            // file mips skipped (picmip, LOD clamp)
    uint32_t flags = 0;              // VTF flags
    ImageFormat format = ImageFormat::Unknown;
    float reflectivity[3] = {};
    float bumpScale = 0;
    bool cube = false;
    bool volume = false;
};

class Texture {
public:
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;

    const std::string& name() const { return name_; }
    const std::string& group() const { return group_; }
    TextureKind kind() const { return kind_; }
    TextureState state() const { return state_.load(std::memory_order_acquire); }
    bool headerReady() const { return headerReady_.load(std::memory_order_acquire); }

    // Blocks until the header job ran, running jobs of frame priority meanwhile. Procedural
    // textures and render targets have their properties from creation.
    void waitForHeader();
    // Valid once headerReady() (or after waitForHeader()). A failed file texture has zero sizes.
    const TextureProps& props() const { return props_; }
    const VtfInfo& vtfInfo() const { return info_; }

    // Safe from any thread at any time.
    TextureView view(uint32_t frame = 0) const;
    // Records that a draw of this frame binds the texture: it is then loaded ahead of unbound ones. True for the frame's first.
    bool markBound(uint64_t frame) { return lastBoundFrame_.exchange(frame, std::memory_order_relaxed) != frame; }
    // Whether the renderer has yet to be asked for its handles of this texture: true for the first asker, until they are given back.
    bool askBinding() { return !bindingAsked_.load(std::memory_order_relaxed) && !bindingAsked_.exchange(true, std::memory_order_relaxed); }
    // The renderer has handles of the texture from bindingMade until bindingReleased, both called by the thread that binds. They are
    // no reference: a texture nobody holds is removed all the same, but it is freed only once they are given back.
    void bindingMade() { bindingHeld_.store(true, std::memory_order_release); }
    void bindingReleased() {
        bindingAsked_.store(false, std::memory_order_relaxed);
        bindingHeld_.store(false, std::memory_order_release);
    }
    bool hasBinding() const { return bindingHeld_.load(std::memory_order_acquire); }
    // Marked for removal: nobody held it when it was asked to go, or when the unused textures were removed. A lookup by name
    // does not find it any more.
    bool removed() const { return dead_.load(std::memory_order_acquire); }

    // The thumbnail, bilinear as the game's samples it: color receives r, g, b in 0..1.
    // A texture without a thumbnail answers yellow (255, 255, 0), as the game's does.
    void lowResColorSample(float s, float t, float* color) const;
    // A resource of the file (sheet data, LOD settings, CRC). Null if absent.
    const uint8_t* resourceData(uint32_t tag, size_t* bytes) const;

    int32_t addRef() { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    int32_t release() { return refs_.fetch_sub(1, std::memory_order_acq_rel) - 1; }
    int32_t refCount() const { return refs_.load(std::memory_order_relaxed); }

    // ---- procedural textures and render targets (game thread)
    // Copies mip `mip` of `frame`/`face` (in `format`, as the VTF stores it) to the GPU texture. Call
    // flushUploads() after the last one.
    bool uploadImage(uint32_t mip, uint32_t frame, uint32_t face, ImageFormat format, const uint8_t* bytes);
    // A rectangle of a texture that is one image (no mips, one frame), which lies inside it; `bytes` is still the whole image.
    // False before the whole image went up once, which defines the pixels around the rectangle, and where only a whole image
    // can go up (GpuUploader::uploadRegion).
    bool uploadRegion(ImageFormat format, const uint8_t* bytes, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    // Submits the copies; the new contents become visible when the GPU has run them.
    void flushUploads();
    // The same, but where the system collects submissions (TextureSystem::collectSubmissions) the copies wait for the next
    // submitCollected: many small updates of a frame then cost one submission.
    void flushUploadsCollected();
    // Bits given at creation (CreateTextureFromBits), kept so that Download() can restore them.
    const std::vector<uint8_t>& retainedBits() const { return retainedBits_; }

    bool isProcedural() const { return kind_ == TextureKind::Procedural; }
    bool isRenderTarget() const { return kind_ == TextureKind::RenderTarget; }
    const GpuTexture* depthTexture() const { return depth_.get(); }
    const RenderTargetDesc& renderTargetDesc() const { return renderTarget_; }

    // Bytes of GPU memory the texture occupies at full residency.
    uint64_t approximateBytes() const;

    // The game's wrapper (ITexture) belonging to this texture, told when the texture goes away.
    struct Front {
        virtual ~Front() = default;
        virtual void textureDestroyed() = 0;
    };
    // Installs the wrapper when the texture has none yet (any thread: material load jobs and the game thread wrap the same texture).
    // False, with nothing changed, when another thread was first.
    bool adoptFront(Front* front) {
        Front* none = nullptr;
        return front_.compare_exchange_strong(none, front, std::memory_order_acq_rel);
    }
    Front* front() const { return front_.load(std::memory_order_acquire); }

    // Exchanges everything but the name, group and wrapper with `other`. False while either has
    // streaming work in flight.
    bool swapContents(Texture& other);

private:
    friend class TextureSystem;
    struct Residency {
        uint32_t firstMip;
        uint32_t version;
    };
    struct Resource {
        uint32_t tag;
        std::vector<uint8_t> bytes;
    };
    struct Job {
        TextureSystem* system = nullptr;
        Texture* texture = nullptr;
        int step = 0;
        int mip = 0;
    };

    Texture(TextureSystem& system, std::string name, std::string group, TextureKind kind);

    void publish(uint32_t firstMip);

    TextureSystem& system_;
    std::string name_, group_;
    TextureKind kind_;
    int32_t pad_ = 0;
    std::atomic<int32_t> refs_{0};

    // The content: written by the creating thread or the texture's own job before it is
    // published through headerReady_ / residency_, then read-only until swapContents.
    TextureProps props_;
    VtfInfo info_;
    std::vector<std::unique_ptr<GpuTexture>> frames_;
    std::unique_ptr<GpuTexture> depth_;
    std::vector<uint8_t> lowRes_;           // RGB888
    uint32_t lowResWidth_ = 0, lowResHeight_ = 0;
    std::vector<Resource> resources_;
    std::vector<uint8_t> retainedBits_;
    RenderTargetDesc renderTarget_;
    std::unique_ptr<ByteSource> source_;    // open while the streaming chain runs
    bool integerHdr_ = false;               // read while HDR was the integer kind: half float pixels are held at a sixteenth
    uint32_t mountGeneration_ = 0;          // TextureSystem::mountGeneration_ when the file was opened

    std::atomic<TextureState> state_{TextureState::New};
    std::atomic<bool> headerReady_{false};
    std::atomic<uint8_t> toldMessages_{0};   // TextureSystem::MessagesDue bits
    std::atomic<const Residency*> residency_{nullptr};
    std::deque<Residency> residencyHistory_;   // residency_ points into it; entries live as long as the texture
    std::atomic<uint64_t> lastBoundFrame_{0};
    std::atomic<bool> bindingAsked_{false};
    std::atomic<bool> bindingHeld_{false};

    G64Counter headerPending_ = {};
    std::atomic<int> pendingJobs_{0};
    std::atomic<int> pendingPublications_{0};
    bool submissionCollected_ = false;      // under the system's publication mutex: listed for the next submitCollected
    bool wholeUploaded_ = false;            // game thread: uploadImage gave the first image of the GPU texture it has now
    uint32_t nextMip_ = 0;                  // the next file mip the chain loads
    std::atomic<bool> dead_{false};         // removed from the system: jobs stop, the sweep deletes it
    std::atomic<uint64_t> deadFrame_{0};    // any thread that gives the last reference back may write it
    Job job_;
    std::atomic<Front*> front_{nullptr};
};

}   // namespace g64tex
