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
    // `name` is the path under materials/ without the extension; the same normalised name gives the same texture.
    Texture* loadFile(std::string_view name, std::string_view group);
    // Says what is wrong with the texture's file once its header is read. For a texture that is used, not one only read ahead.
    void tellMessages(Texture& texture) { tellMessages(texture, Used); }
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
    // True when replacements were started and every one of them has finished streaming (game thread).
    bool replacementsReady() const;
    // Swaps each finished replacement into the texture it was read for. No thread may read the textures meanwhile: the caller
    // runs it with the render thread idle and the material system's load jobs paused. The old contents are freed once the GPU
    // frames that may draw with them are done.
    void applyReplacements();
    // Applies what was uploaded to `texture` so far, before the next frame does it, and waits for the copies that still run. The caller
    // holds the texture.
    void finishUploads(Texture& texture);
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
    std::mutex deferredMutex_;
    std::vector<Deferred> deferred_;
    std::atomic<uint64_t> frameBytes_{0};

    std::vector<Replacement> replacements_;   // game thread
    std::vector<Retired> retired_;            // game thread

    std::atomic<uint32_t> activeChains_{0};
    std::atomic<uint64_t> loaded_{0}, failed_{0}, mipsUploaded_{0}, bytesUploaded_{0}, deferredCount_{0};
    std::unique_ptr<GpuTexture> standIns_[static_cast<size_t>(StandInKind::Count)];
};

}   // namespace g64tex
