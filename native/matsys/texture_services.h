// TextureServices over the texture library (render/textures): materials get the library's ITexture fronts, and the
// shader API gets a handle per texture frame, made by importing the library's D3D12 resource into sa12.
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <string>

#include "render/textures/gmod_texture.h"
#include "sa12/sa12_import.h"
#include "shader_services.h"
#include "texture_names.h"

namespace g64ms {

// The game's Filtering Mode (mat_trilinear, mat_forceaniso); at first as in a new MaterialSystem_Config_t.
struct TextureFiltering {
    bool trilinear = true;
    int anisotropicLevel = 1;
};

// load, loadCubeMap, awaitHeader, retain and release may be called from any thread. The rest is used by one thread at a time:
// the thread that binds textures.
class StreamingTextureServices final : public TextureServices {
public:
    // `names` outlives the services; null for a stack whose names stand for themselves only.
    explicit StreamingTextureServices(g64tex::TextureSystem& system, TextureNames* names = nullptr) : system_(system), names_(names) {}
    StreamingTextureServices(const StreamingTextureServices&) = delete;
    StreamingTextureServices& operator=(const StreamingTextureServices&) = delete;
    ~StreamingTextureServices() override;

    // A missing or broken file gives a texture that draws as the error stand-in (never null).
    ITexture* load(const char* name, const char* textureGroup, int creationFlags) override;
    ITexture* find(const char* name, const char* textureGroup, int creationFlags) override;
    ITexture* loadCubeMap(const char* name, int creationFlags) override;
    ITexture* readAhead(const char* name, const char* textureGroup, bool cubemap) override;
    bool awaitHeader(ITexture* texture) override;
    ShaderApiTextureHandle apiHandle(ITexture* texture, int frame, int channel) override;
    void markBound(ITexture* texture) override;
    bool askBinding(ITexture* texture) override;
    void makeBindings(ITexture* texture) override;
    ShaderApiTextureHandle apiDepthHandle(ITexture* texture) override;
    void actualSize(ITexture* texture, int& width, int& height) override;
    void retain(ITexture* texture) override;
    void release(ITexture* texture) override;

    // The game's ITexture for a library texture, made on first use; it lives as long as the texture.
    ITexture* wrap(g64tex::Texture* texture);
    // Whether load would find a texture without reading a file.
    bool isLoaded(const char* name);
    // The name to load for `name`: itself when a texture has it, else what it is an alias of (0x4D5B0).
    std::string realName(const char* name) const;

    // The filtering of every mipped texture, from now on and of the handles made so far. With the render thread idle.
    void setFiltering(const TextureFiltering& filtering);

    // Deletes the shader API handles of the textures nobody holds, or of those that were removed (Texture::removed) and wait for
    // their handles to go. On the thread that binds, or with it idle.
    void releaseUnusedHandles();
    void releaseRemovedHandles();
    size_t textureCount() const { return bindings_.size(); }
    // Imports and retargets made so far (the second counts streaming steps and stand-in swaps).
    uint64_t imports() const { return imports_; }
    uint64_t retargets() const { return retargets_; }
    // Textures marked bound for the streaming, once per texture and frame: the same whichever thread drew.
    uint64_t boundMarks() const { return boundMarks_.load(std::memory_order_relaxed); }

private:
    struct Binding {
        intptr_t handle = 0;
        const g64tex::GpuTexture* gpu = nullptr;
        uint32_t firstMip = 0;
        uint32_t version = 0;
        // What sa12 made the handle for (Sa12ImportInfo): a retarget keeps them, so a change of either imports anew.
        uint8_t target = 0;
        bool mipped = false;
        bool ahead = false;     // made by makeBindings, and nothing has drawn with it since
        int srvFormat = 0, rtvFormat = 0, rtvSrgbFormat = 0, dsvFormat = 0;
    };
    // The handles of one texture, by animation frame.
    using FrameBindings = std::map<uint32_t, Binding>;

    // The frame key of a render target's separate depth buffer in a texture's bindings.
    static constexpr uint32_t kDepthKey = 0xFFFFFFFFu;
    // The most animation frames makeBindings makes handles for; a draw makes those of later frames.
    static constexpr uint32_t kFramesAhead = 64;

    ShaderApiTextureHandle bind(g64tex::Texture& source, uint32_t frameKey, g64tex::TextureView view);
    // A render target of the null format: it has no GPU resource, and sa12 gets a target of its size without one.
    static bool isNullTarget(const g64tex::Texture& texture);
    // A draw binds what makeBindings made.
    void noteDrawn(g64tex::Texture& source, uint32_t frameKey);
    ShaderApiTextureHandle bindNullTarget(g64tex::Texture& source, uint32_t version);
    void releaseBindings(g64tex::Texture& texture, FrameBindings& frames);
    void releaseHandlesWhere(bool (*gone)(const g64tex::Texture& texture));
    bool importView(g64tex::Texture& texture, const g64tex::TextureView& view, Binding& binding);
    bool retargetView(const g64tex::Texture& texture, const g64tex::TextureView& view, Binding& binding);
    void applySampler(const g64tex::Texture& texture, const Binding& binding) const;
    // A colour target starts opaque black.
    static void clearTarget(const g64tex::GpuTexture& gpu, intptr_t handle);
    void writeViews(const g64tex::GpuTexture& gpu, uint32_t firstMip, const Sa12ImportedViews& views) const;
    void markBound(g64tex::Texture& texture);
    // Marks `texture` bound in `frame` for the streaming (DrawRunThread::Deferred on a worker).
    static void applyBoundMark(void* services, void* texture, uint64_t frame);

    // The binding of (texture, frame key), through the cache in front of the two maps; null when there is none yet.
    Binding* cachedBinding(g64tex::Texture* texture, uint32_t frameKey);
    void rememberBinding(g64tex::Texture* texture, uint32_t frameKey, Binding* binding);
    // What a draw binds of `source` now: its view, or a stand-in while the header is not read.
    g64tex::TextureView currentView(const g64tex::Texture& source, uint32_t frameIndex) const;
    // Brings the binding a parallel run's thread found behind its texture up to date (DrawRunThread::Deferred).
    static void refreshBinding(void* services, void* texture, uint64_t frameKey);
    // The maps only, changing nothing: what a parallel run's threads use (draw_run.h).
    const Binding* existingBinding(g64tex::Texture& texture, uint32_t frameKey) const;
    // Every erase from the maps moves the generation, which empties the cache (its pointers may be gone).
    void forgetBindings() { ++bindingGeneration_; }

    // The lightmap page `name` stands for, if it does.
    ITexture* lightmapPage(const std::string& name);
    // As stock (0x4D520): an alias only finds a texture that is in use; else the file of the name itself is loaded.
    std::string nameToLoad(const char* name, std::string real) const;

    g64tex::TextureSystem& system_;
    TextureNames* names_;
    TextureFiltering filtering_;
    std::map<g64tex::Texture*, FrameBindings> bindings_;
    // Render thread, as the maps: the bindings looked up last, direct-mapped by texture and frame key. A draw binds a handful of
    // textures, most of them bound by the draws before it, and the two map lookups cost more than the rest of the bind.
    struct CachedBinding {
        g64tex::Texture* texture = nullptr;
        uint32_t frameKey = 0;
        uint64_t generation = 0;
        Binding* binding = nullptr;
    };
    static constexpr size_t kCachedBindings = 256;
    CachedBinding bindingCache_[kCachedBindings];
    uint64_t bindingGeneration_ = 1;
    uint64_t imports_ = 0, retargets_ = 0;
    std::atomic<uint64_t> boundMarks_{0};   // a worker's marks count when its run is kept (markBound)
};

}   // namespace g64ms
