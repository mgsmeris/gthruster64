// Owns the textures, the stand-ins and the streaming work.
#pragma once
#include "texture.h"

#include <functional>

namespace g64tex {

namespace gmod { class ITexture; }

struct TextureSystemConfig {
    const G64Core* core = nullptr;
    ID3D12Device* device = nullptr;
    GpuUploader* uploader = nullptr;
    const FileOpener* files = nullptr;
    uint64_t frameUploadBudget = 16ull << 20;    // bytes of mips started per frame
    uint32_t tailMaxDimension = 32;              // the first load covers every mip up to this size
    int picmip = 0;
    void (*warn)(const char* format, ...) = nullptr;   // the game's console, for what stock says about a file (any thread); null: nowhere
    bool (*integerHdr)() = nullptr;              // whether HDR is the integer kind now (any thread); null: never
    bool reversedDepth = false;                  // depth buffers are floats with 1 at the near plane (the renderer's convention, sa12/depth.h)
};

struct TextureStats {
    uint64_t texturesLoaded = 0, texturesFailed = 0;
    uint64_t mipsUploaded = 0, bytesUploaded = 0;
    uint64_t jobsDeferred = 0;
    uint32_t chainsActive = 0;
};

class TextureSystem {
public:
    // Null when the stand-ins cannot be made.
    static std::unique_ptr<TextureSystem> create(const TextureSystemConfig& config);
    ~TextureSystem();

    // ---- creating textures (game thread). Every one returns the texture with one reference.
    // `name` is the path under materials/ without the extension; the same normalised name gives the same texture, until that one
    // is removed, or was only read ahead when files are mounted (noteMount): the name's file is then read anew. Any thread.
    Texture* loadFile(std::string_view name, std::string_view group);
    // Says what is wrong with the texture's file once its header is read. For a texture that is used, not one only read ahead.
    void tellMessages(Texture& texture) { tellMessages(texture, Used); }
    // The texture the name gives now, null when there is none or it was removed.
    Texture* findLoaded(std::string_view name) const;
    Texture* createProcedural(std::string_view name, std::string_view group, uint32_t width, uint32_t height, ImageFormat format,
                              uint32_t flags);
    // The mips are `mips` levels of `format` data packed from the largest down, `bytes` long in all.
    Texture* createFromBits(std::string_view name, std::string_view group, uint32_t width, uint32_t height, int mips,
                            ImageFormat format, const uint8_t* bits, size_t bytes, uint32_t flags);
    // For RenderTargetUse::Redefine no thread may read the textures meanwhile, as for applyReplacements.
    Texture* createRenderTarget(std::string_view name, std::string_view group, const RenderTargetDesc& desc);
    RenderTargetUse renderTargetUse(std::string_view name, const RenderTargetDesc& desc) const;

    void release(Texture* texture);                       // drops one reference; the texture stays until swept or removed
    void removeIfUnreferenced(Texture* texture);          // the DeleteIfUnreferenced rule
    // Removes every texture nobody holds, as stock does when materials have been unloaded (0x57100). A removed texture is freed by a
    // later frame, once its jobs have ended, the GPU is past the frames that drew with it and the renderer has given its handles back.
    void removeUnused();
    // The files a name gives may be other ones from now on (the game mounted or unmounted content).
    void noteMount() { mountGeneration_.fetch_add(1, std::memory_order_relaxed); }
    // True once after a texture was removed that the renderer still has handles of: the thread that binds is to give those of
    // the removed textures back (Texture::removed, Texture::bindingReleased).
    bool takeHandlesToRelease() {
        return handlesToRelease_.load(std::memory_order_relaxed) && handlesToRelease_.exchange(false, std::memory_order_acq_rel);
    }
    // Recreates the render targets whose size follows the back buffer.
    void onBackBufferResized(int width, int height);

    // ---- frame work (game thread)
    // Starts frame `frame` (a lower number than the current one keeps the current one), resumes deferred mips and pumps. When the HDR
    // type changed, the half float textures read for the other one are read again as setPicmip does.
    void beginFrame(uint64_t frame);
    // Applies finished uploads and frees dead textures. Cheap when idle.
    void pump();
    // What empties a render target to opaque black, as stock's Download does to one (0x3FF4A). Set by whoever draws; none: nothing.
    void setTargetClear(std::function<void(gmod::ITexture*)> clear) { targetClear_ = std::move(clear); }
    void clearTarget(gmod::ITexture* target) const { if (targetClear_) targetClear_(target); }
    void setLoading(bool loading) { loading_.store(loading, std::memory_order_relaxed); }
    // A new texture detail. Every loaded file texture whose first mip it changes is read again into a replacement, in the
    // background, while the texture keeps drawing what it holds; applyReplacements puts them in place.
    void setPicmip(int picmip);
    // Reads the file of every loaded file texture `wanted` picks again, one that failed too, in the way setPicmip does: the texture
    // draws what it holds until applyReplacements. The number picked.
    size_t reread(const std::function<bool(const Texture&)>& wanted);
    // True when replacements were started and every one of them has finished streaming (game thread).
    bool replacementsReady() const;
    // Swaps each finished replacement into the texture it was read for. No thread may read the textures meanwhile: the caller
    // runs it with the render thread idle and the material system's load jobs paused. The old contents are freed once the GPU
    // frames that may draw with them are done.
    void applyReplacements();
    // Applies what was uploaded to `texture` so far, before the next frame does it, and waits for the copies that still run. The caller
    // holds the texture.
    void finishUploads(Texture& texture);
    // Set once, before the first upload, by a renderer that calls submitCollected before it hands any draw to the thread that
    // executes it, and has that thread call awaitCollected before it runs the draw: Texture::flushUploadsCollected then leaves
    // its copies for that call. A draw recorded after an upload finds the copies on the GPU, or the wait has reached its limit.
    void collectSubmissions() { collectsSubmissions_ = true; }
    // Submits the collected copies; false when there were none, which is nearly free. True also for the first call after
    // finishUploads submitted them in its place: they are still to be waited for. Any thread.
    bool submitCollected();
    // Returns once the copies of every submitCollected so far are on the GPU, or the wait has reached its limit. Any thread.
    void awaitCollected();
    // Waits until no chain is running and every upload has been applied (tests, shutdown).
    bool waitForIdle(uint32_t timeoutMs);

    TextureView standIn(StandInKind kind) const;
    ID3D12Device* device() const { return config_.device; }
    GpuUploader& uploader() const { return *config_.uploader; }
    const G64Core* core() const { return config_.core; }
    int backBufferWidth() const { return backWidth_; }
    int backBufferHeight() const { return backHeight_; }
    uint64_t frame() const { return frame_.load(std::memory_order_relaxed); }
    bool integerHdrNow() const { return config_.integerHdr && config_.integerHdr(); }
    int picmip() const { return picmip_.load(std::memory_order_relaxed); }
    TextureStats stats() const;

    // Normalises a name as the game does for lookups: lower case, forward slashes, no extension.
    static std::string normalizeName(std::string_view name);

private:
    friend class Texture;
    enum MessagesDue : uint8_t { Used = 1, HeaderRead = 2 };
    void tellMessages(Texture& texture, MessagesDue now);
    enum Step { StepHeader, StepTail, StepMip };
    struct Publication {
        Texture* texture;
        uint32_t firstMip;
        uint64_t fence;
    };
    struct Deferred {
        Texture* texture;
        int mip;
    };
    // A file texture read again at the current picmip and HDR type, for the texture of the same name (rereadStale).
    struct Replacement {
        Texture* target;
        std::unique_ptr<Texture> contents;
    };
    // Contents no texture shows any more: the old contents after a swap, or a replacement overtaken by a newer picmip. Freed
    // once no job works on them and the frames that may still draw with them are done.
    struct Retired {
        std::unique_ptr<Texture> contents;
        uint64_t frame;
    };

    explicit TextureSystem(const TextureSystemConfig& config) : config_(config) {}
    std::function<void(gmod::ITexture*)> targetClear_;
    bool createStandIns();
    Texture* adopt(std::unique_ptr<Texture> texture);
    // The texture the name gives now, with a reference more; null as findLoaded.
    Texture* holdLoaded(std::string_view name);
    void markDead(Texture& texture);
    void startChain(Texture& texture);
    void submitStep(Texture& texture, Step step, int mip);
    static void runJob(void* context);
    void runStep(Texture& texture, Step step, int mip);
    void stepHeader(Texture& texture);
    void stepTail(Texture& texture);
    void stepMip(Texture& texture, int mip);
    bool uploadMips(Texture& texture, int firstMip, int lastMip);
    void finishChain(Texture& texture);
    void failTexture(Texture& texture, const char* reason);
    void addPublication(Texture& texture, uint32_t firstMip, uint64_t fence);
    // Starts a replacement for every loaded file texture whose picmip or HDR type is no longer the current one (game thread).
    void rereadStale(const char* reason);
    void startReplacement(Texture& target);
    // Whether the texture's half float pixels were read for another HDR type than the current one.
    bool staleHdr(const Texture& texture) const;
    uint32_t chooseBaseMip(const VtfInfo& info) const;
    G64Priority priorityFor(const Texture& texture) const;
    bool createFileResources(Texture& texture);
    bool createRenderTargetResources(Texture& texture, int width, int height);
    static RenderTargetDesc redefined(const Texture& held, RenderTargetDesc desc);
    void resumeDeferred();
    void sweep();
    void freeRetired();
    void log(const char* format, ...) const;

    TextureSystemConfig config_;
    std::atomic<uint64_t> frame_{0};
    std::atomic<uint32_t> deadCount_{0};   // textures marked dead and not yet removed: the sweep runs only while there are any
    std::atomic<bool> handlesToRelease_{false};   // a dead texture waits for the renderer's handles of it
    std::atomic<uint32_t> mountGeneration_{1};    // counts noteMount
    std::atomic<bool> loading_{false};
    std::atomic<int> picmip_{0};
    bool frameIntegerHdr_ = false;         // game thread: the HDR type the last frame saw
    std::atomic<bool> hdrStale_{false};    // a header arrived for a texture staleHdr is true of
    int backWidth_ = 1920, backHeight_ = 1080;

    mutable std::mutex mutex_;                                  // textures_, byName_
    std::vector<std::unique_ptr<Texture>> textures_;
    std::unordered_map<std::string, Texture*> byName_;

    std::mutex publicationMutex_;
    std::vector<Publication> publications_;
    bool collectsSubmissions_ = false;
    std::vector<Texture*> collected_;          // under publicationMutex_: textures whose copies wait for submitCollected
    std::atomic<bool> hasCollected_{false};
    std::atomic<uint64_t> collectedFence_{0};  // the uploader's fence value of the last submitCollected that had copies
    std::atomic<bool> collectedUnawaited_{false};   // finishUploads submitted collected copies; the next submitCollected says so
    std::mutex deferredMutex_;
    std::vector<Deferred> deferred_;
    std::atomic<uint64_t> frameBytes_{0};

    std::vector<Replacement> replacements_;   // game thread
    std::vector<Retired> retired_;            // game thread
    std::vector<std::unique_ptr<Texture>> freeing_;   // the job's while freeJob_ is pending, else the game thread's
    G64Counter freeJob_ = {};

    std::atomic<uint32_t> activeChains_{0};
    std::atomic<uint64_t> loaded_{0}, failed_{0}, mipsUploaded_{0}, bytesUploaded_{0}, deferredCount_{0};
    std::unique_ptr<GpuTexture> standIns_[static_cast<size_t>(StandInKind::Count)];
};

}   // namespace g64tex
