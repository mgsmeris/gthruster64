// Material: the object the game holds as an IMaterial. One class implements the 58 IMaterial slots and the
// 42 IMaterialInternal slots GMod's CMaterial has (100 in all, no destructor slot); the order is
// gmod/imaterial.h's. Everything that needs the render backend (textures, state snapshots, proxies, drawing)
// answers the "not loaded yet" value until the phases that provide it.
//
// A .vmt whose shader is "Subrect" makes a sub-rectangle of another material, its page (a decal or particle atlas):
// stock builds a CMaterialSubRect for it (vtable 0xAF1A0), which keeps its own name, reference count, variables and
// rectangle and hands every other call to the page. Here the same Material object becomes one when its file is read,
// since with streaming the object is handed out before the file is: the calls stock forwards check subRectPage().
#pragma once
#include <xmmintrin.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "diag.h"
#include "draw_run.h"
#include "gmod/imaterial.h"
#include "material_loader.h"
#include "material_proxies.h"
#include "material_var.h"
#include "render_state.h"
#include "shader_services.h"
#include "shader_catalog.h"
#include "vmt.h"

namespace g64tex::gmod {
class ITexture;
}

namespace g64ms {

class MaterialDict;
class VarBlock;
class VarBlockPool;

// The conditional prefixes of a key ("gpu>=2?$detail") are decided by the machine, not by the file.
struct MaterialConditions {
    int gpuLevel = 3;
    bool lowFill = false;
    // Asked for each key, since the HDR mode can change: HDR is on, the hardware blends in linear light. Unset: no.
    std::function<bool()> hdr, srgb;
    std::function<int()> dxLevel;   // unset: 95
};

// The shader names the stock loader rewrites before looking a shader up (RVA 0x1F570, FUN_18000f570).
std::string_view ResolveShaderAlias(std::string_view name);

class Material final : public IMaterialInternal {
public:
    Material(MaterialDict& dict, std::string name, std::string textureGroup, bool manual);

    // Takes the final (patch-expanded) document and builds the vars. False when no shader can be found.
    bool setSource(std::unique_ptr<VmtDoc> source);
    // The first reading leaves $ignorez out; a refresh reads it, as in stock (0x10AB1, 0x10F03).
    void readForModel() { onModel_ = true; }

    // ---- streaming (material_loader.h, docs/materialsystem-rewrite.md section 16)
    // A material the dictionary makes for a file in streaming mode starts unread: its load job reads and parses the .vmt, builds the
    // variables and initialises the shader. While the job is queued or running, every call below and every IMaterial call that reads
    // or changes what the job writes waits for it (a job nobody has started runs on the calling thread). loadPending, shaderReady,
    // requestLoad and the identity getters never wait.
    void markUnread() { unread_ = true; }
    // The .vmt of an unread material, read ahead of its load job, which builds from it instead of reading. Before requestLoad.
    void setPrereadSource(std::unique_ptr<VmtDoc> document) {
        declared_.store(declaredIn(*document), std::memory_order_relaxed);
        prereadSource_ = std::move(document);
    }
    // The dictionary's, under its lock: which files a prefetch made the material from (MaterialDict::mounts_), 0 once a find gave it out.
    uint32_t prefetchedAt() const { return prefetchedAt_; }
    void setPrefetchedAt(uint32_t mounts) { prefetchedAt_ = mounts; }
    // Game thread. Queues the load job unless one is pending or the material is complete. Does nothing without a shader runtime to
    // initialise the shader with, unless the file is still to be read.
    void requestLoad(G64Priority priority);
    // Game thread, for the materials of a model, which are looked up one after the other: requests the load and waits only for that of a
    // sub-rectangle. It looks up its page, not as a model's material, and whether that lookup or one for a model comes first decides how
    // the page is read (readForModel).
    void loadAhead();
    bool loadPending() const {
        const LoadPhase phase = ticket_->phase.load(std::memory_order_acquire);
        return phase == LoadPhase::Queued || phase == LoadPhase::Running;
    }
    // The job is finished (or never needed) and the shader state is built: the material can be drawn.
    // While the load is pending: whether the file declares proxies. Known once the job has read it; before that the file is read for it
    // here, on the game thread, once.
    bool pendingHasProxies() { return (pendingDeclares() & kDeclaresProxies) != 0; }
    // The same for whether the file makes a sub-rectangle: the only kind of material whose load looks another one up, its page.
    bool pendingIsSubRect() { return !manual_ && (pendingDeclares() & kDeclaresSubRect) != 0; }
    bool shaderReady() const { return !loadPending() && renderState_; }
    // The file could not be read by the load job: the material has no vars and draws nothing.
    bool loadFailed() const { return failed_; }
    void awaitLoad() const;
    // Takes back a queued load job, or waits for a running one (teardown: the job uses the dictionary and the runtime).
    void cancelLoad();
    uint16_t handle() const { return handle_; }
    void setHandle(uint16_t handle) { handle_ = handle; }
    void markError() { error_ = true; }
    const std::string& nameString() const { return name_; }
    // The page of a sub-rectangle material, null for any other; waits for the load, which decides it. Binds draw with the page.
    Material* subRectPage() const {
        settle();
        return page_;
    }
    // Drops the page reference without touching the page again: the dictionary's teardown, where the page may already be gone.
    void forgetPage() {
        page_ = nullptr;
        for (const std::unique_ptr<MaterialVar>& var : vars_) var->forgetKept();
    }
    // ---- a change of the shader configuration (material_rebuild.h). Game thread, with the load jobs paused and every recorded frame drawn.
    // Builds the vars and shader state the .vmt gives under the configuration the shaders read now, beside the ones the material draws
    // with. Nothing to do for a material that has no shader state yet: its load comes later and sees the new configuration itself.
    void buildReplacement(uint32_t generation);
    bool needsReplacement(uint32_t generation) const { return renderState_ && !page_ && source_ && replacementGeneration_ != generation; }
    // Puts the replacement of `generation` in; false when there is none. The old state stays behind until dropReplacement.
    bool adoptReplacement(uint32_t generation);
    // From now on, on this thread, remembers which vars are set outside a load; 0 stops it.
    static void watchVarChanges(uint32_t change);
    // Frees what buildReplacement or adoptReplacement left beside the material's own state; false when there was nothing.
    bool dropReplacement();
    // Counts every material made; a later one has the higher number.
    uint64_t serial() const { return serial_; }
    static uint64_t nextSerial() { return s_nextSerial.load(std::memory_order_relaxed); }

    // ---- shader binding (ShaderSystem reads and fills these)
    IShader* shader() const { return shaderDef_ ? shaderDef_->shader : nullptr; }
    // The shader the vars were built for: its parameter list is the layout of GetShaderParams (SetShader renames only).
    const ShaderDef* shaderDef() const { return shaderDef_; }
    // Whether the shader's InitShaderParams ran on these vars. It converts some in place (a sprite's orientation, from its name to a
    // number), so it runs once for the vars buildVars made, as stock's does (0xF998), and not again when a refresh kept them.
    bool shaderParamsInitialised() const { return shaderParamsInitialised_; }
    void setShaderParamsInitialised() { shaderParamsInitialised_ = true; }
    ShaderRenderState* renderState() const { return renderState_.get(); }
    const std::shared_ptr<ShaderRenderState>& sharedRenderState() const { return renderState_.share(); }
    uint64_t renderStateSerial() const { return renderState_.serial(); }
    void setRenderState(std::shared_ptr<ShaderRenderState> state) {
        renderState_.set(std::move(state));
        translucentAt_.reset();
    }
    // Rebuilds the vars for another shader: the fallback a shader names for the hardware (IShader::GetFallbackShader).
    // Proxies run, in the order added, every time the material is bound. The material gives each back to its factory
    // when it is destroyed. `factory` made the proxy and stays alive for as long as the material does.
    void addProxy(IMaterialProxy* proxy, IMaterialProxyFactory* factory) {
        proxiesMayChange();
        proxies_.add(proxy, factory);
    }
    // Makes the proxies of the .vmt once after the vars are ready; a no-op until the material is uncached again. Game thread
    // only: the factory and every proxy's Init are client.dll code that may reach Lua, and the game thread iterates the
    // proxies at each bind. Precache does not make them, since the render thread precaches materials as it draws.
    void ensureProxies();
    ~Material();
    bool useFallbackShader(std::string_view shaderName);
    const std::string& shaderName() const { return shaderName_; }
    // ---- the queued draw path (render_queue.h): the vars a draw reads, and what the recording side remembers
    // The params a shader reads while drawing: the snapshot the bound command carries, else the live vars. Each thread of a parallel
    // run (draw_run.h) has its own selection: its slices bind and draw the same material at the same time.
    IMaterialVar** drawParams() {
        IMaterialVar** params = drawValues_[drawSlot()].params;
        return params ? params : paramPointers_.data();
    }
    // The shader state those vars were copied with. The game thread may have made the material another one since, or uncached it.
    ShaderRenderState* drawState() const {
        const DrawValues& values = drawValues_[drawSlot()];
        return values.params ? values.state : renderState_.get();
    }
    // The change id those vars had. The live one may be ahead: the game thread changes the material again while its draws are recorded.
    uint32_t drawChangeId() const { return drawValues_[drawSlot()].params ? drawValues_[drawSlot()].changeId : GetChangeID(); }
    // Render thread (or a run's thread) only: selects the snapshot of the next draws (empty for the live vars).
    void setDrawValues(const DrawValues& values) { drawValues_[drawSlot()] = values; }
    const DrawValues& drawValues() const { return drawValues_[drawSlot()]; }
    // A run's worker starts with the render thread's selection of the material bound at its slice's start.
    void copyDrawValues(int fromSlot, int toSlot) { drawValues_[toSlot] = drawValues_[fromSlot]; }
    // Precache would do nothing: the material is loaded and its shader state made (or it has none to make).
    bool drawReady() const {
        return !loadPending() && !unread_ && !(source_ && !precachedVars_) && (renderState_ || page_ || !precachedVars_);
    }
    // The reference a recorded draw holds until its buffer has been executed. Game thread.
    void keepForFrame() {
        IncrementReferenceCount();
        ++frameReferences_;
    }
    void dropFromFrame() {
        --frameReferences_;
        DecrementReferenceCount();
    }
    // Game thread only: the frame this material was last kept alive for, and the vars snapshot made for its last bind.
    uint64_t lastQueuedFrame() const { return lastQueuedFrame_; }
    void setLastQueuedFrame(uint64_t frame) { lastQueuedFrame_ = frame; }
    // Game thread only: what the first bind of this material in a pass over static props found out (StudioServices::prepareBind).
    struct PassBind {
        uint64_t pass = 0;
        Material* drawn = nullptr;   // the material itself, or its page
    } passBind;
    // Game thread only: the record of a model draw's bind (StudioServices::prepareBind) that lies in the render buffer `buffer`, which keeps
    // the material and the published block. Every draw recorded into that buffer may use it until the material has another block.
    struct HeldBind {
        void* record = nullptr;
        uint64_t buffer = ~0ull;
    };
    void holdBind(const HeldBind& bind) { heldBind_ = bind; }
    // That record, when the bind of a draw would come out the same: after holdsDraw, which says no to a material that has to be loaded, has
    // proxies or is a part of a page. `tinted`: the draw brings a colour of its own.
    void* heldBind(uint64_t buffer, bool tinted) const {
        const uint32_t changeId = changeId_.load(std::memory_order_relaxed);
        const bool holds = heldBind_.buffer == buffer && publishedVars_ && publishedChangeId_ == changeId && translucentAt_ == changeId &&
                           (knownVarsFound_ & kLightmapHeld) && lightmapAt_ == changeId && (tinted || !tintMoved_ || !tintUnpublished());
        return holds ? heldBind_.record : nullptr;
    }
    // Brings what heldBind and holdsDraw read near.
    void expectDraw() const { _mm_prefetch(reinterpret_cast<const char*>(&changeId_), _MM_HINT_T0); }
    // ---- the modulation a model draw leaves in $color and $alpha (StudioServices::modulate). Game thread, on a loaded material.
    // The draw brings its own colour to the render thread, so the write is not reported as a change: the block of the variables and the
    // shader's caches stay good for the model draws, and a draw that does read the two variables is told by tintUnpublished.
    // A null `color` leaves $color.
    bool holdsModulation(const float* color, float alpha) const {
        return modulationAt_ == changeId_.load(std::memory_order_relaxed) && modulation_[3] == alpha &&
               (!color || (modulation_[0] == color[0] && modulation_[1] == color[1] && modulation_[2] == color[2]));
    }
    void modulateUnreported(const float* color, float alpha);
    // The same for $lightmap and a draw with the lightmap `texture`, which is null for most: whether a write would change nothing. Never
    // for a material with proxies, which see to it anew for every mesh, or a sub-rectangle, whose page has the variable.
    bool holdsLightmap(const void* texture) const {
        return (knownVarsFound_ & kLightmapHeld) && lightmapAt_ == changeId_.load(std::memory_order_relaxed) && lightmapHeld_ == texture;
    }
    // Whether modulateUnreported and a write of $lightmap would change nothing, and with that whether the material is translucent now.
    bool holdsDraw(const float* color, float alpha, const void* lightmap, bool* translucent) const {
        if (!translucentAt_ || !holdsLightmap(lightmap) || translucentAt_ != lightmapAt_ || !holdsModulation(color, alpha)) return false;
        *translucent = translucentOpaque_ || alpha < 1.0f;
        return true;
    }
    void noteLightmap(const void* texture) {
        if (page_ || loadPending() || HasProxy()) return;
        lightmapHeld_ = texture;
        lightmapAt_ = changeId_.load(std::memory_order_relaxed);
        knownVarsFound_ |= kLightmapHeld;
    }
    // Whether what the material draws covers what is behind it, as SoftwareOcclusion::solid found it out: nullopt when that has to be asked
    // again. Never kept for a sub-rectangle, whose page the question is about, or a material without its shader state.
    std::optional<bool> heldSolid() const;
    void noteSolid(bool solid);     // for a material that is drawReady()
    // Whether the published block has other values of $color and $alpha than the material.
    bool tintUnpublished() const;
    void reportTint() { changeId_.fetch_add(1, std::memory_order_relaxed); }
    VarBlock* publishedVars() const { return publishedVars_; }
    uint32_t publishedChangeId() const { return publishedChangeId_; }
    // Takes the caller's reference on `block` and gives back the one held for the block before.
    void publishVars(VarBlock* block, uint32_t changeId);
    void releasePublishedVars() {
        publishVars(nullptr, 0);
        keepShadowBlock({});
        modulationAt_.reset();
    }
    // The block of a shadow's material that cuts the shadow with this material's texture (StudioServices::setShadowedMaterial): one draw
    // after another shows a different mesh's material there, and a new copy of both materials' variables is dear. Game thread.
    struct ShadowBlock {
        VarBlock* block = nullptr;     // holds a reference
        uint64_t shadowValues = 0;     // which values and shader state the shadow's material had, apart from the variable that names this one
        uint32_t changeId = 0;         // this material's
        float shadowTint[4] = {}, tint[4] = {};
    };
    const ShadowBlock& shadowBlock() const { return shadowBlock_; }
    // Takes over the caller's reference on `kept.block` and gives back the one held before.
    void keepShadowBlock(const ShadowBlock& kept);
    // $color and $alpha as they are now, reported or not.
    void readTint(float tint[4]) const;
    // The pool the material's blocks are reused from (var_block.h), made on first use. Game thread.
    const std::shared_ptr<VarBlockPool>& blockPool();
    // Whether the variable got a value after the material had the change id `changeId`. Only while there is a pool. Game thread.
    bool varWrittenSince(size_t index, uint32_t changeId) const { return static_cast<int32_t>(varWrites_[index] - changeId) > 0; }
    size_t varCount() const { settle(); return vars_.size(); }
    MaterialVar* varAt(size_t index) const { return vars_[index].get(); }
    // For a material that only stands for the copies of another's vars (VarBlock): what its GetShaderParams returns.
    void showParams(IMaterialVar** params, size_t count) { paramPointers_.assign(params, params + count); }
    MaterialDict& dict() const { return dict_; }

    // ---- IMaterial. The comment "page" marks the calls a sub-rectangle hands to its page, as stock does.
    const char* GetName() const override { return name_.c_str(); }
    const char* GetTextureGroupName() const override { return textureGroup_.c_str(); }
    int GetPreviewImageProperties(int* width, int* height, int* imageFormat, bool* isTranslucent) const override;   // page
    int GetPreviewImage(unsigned char* data, int width, int height, int imageFormat) const override;                // page
    int GetMappingWidth() override { return mappingSize(false); }
    int GetMappingHeight() override { return mappingSize(true); }
    int GetNumAnimationFrames() override;   // page
    bool InMaterialPage() override { return subRectPage() != nullptr; }
    void GetMaterialOffset(float* offset) override;
    void GetMaterialScale(float* scale) override;
    IMaterial* GetMaterialPage() override { return subRectPage(); }
    IMaterialVar* FindVar(const char* name, bool* found, bool complain = true) override;
    // $treesway, null without one. Asked for every model tested against the occluders, so the material remembers where it is. Game thread.
    const IMaterialVar* treeSwayVar() { return knownVar(KnownVar::TreeSway); }
    // Whether the shader reads the model matrix of a model with bones besides the skinning: to sway, or because it does not skin. True for a
    // shader not known to leave it alone. Game thread.
    bool readsModelMatrix();
    // $lightmap, asked for every mesh that is drawn.
    MaterialVar* lightmapVar() { return knownVar(KnownVar::Lightmap); }
    // $translucent_material, asked for every mesh that is drawn into a shadow.
    MaterialVar* shadowedMaterialVar() { return knownVar(KnownVar::ShadowedMaterial); }
    // One of the variables every draw of an eye writes: `which` is an sr::EyeVar.
    MaterialVar* eyeVar(size_t which) {
        completeVars();
        if (Material* page = subRectPage()) page->completeVars();   // its load may still run
        return knownVar(static_cast<KnownVar>(static_cast<size_t>(KnownVar::FirstEye) + which));
    }
    // The mapping size of the representative texture; 64 without one (stock 0x11000). The engine divides the texture coordinates of the
    // world's surfaces by it: water, which has a normal map only, gets the size of its waves from it. vguimatsurface sizes its texture
    // regions by it. A sub-rectangle's is its $Size.
    int mappingSize(bool height);
    void IncrementReferenceCount() override { refCount_.fetch_add(1, std::memory_order_relaxed); }
    void DecrementReferenceCount() override { refCount_.fetch_sub(1, std::memory_order_relaxed); }
    int GetEnumerationID() const override { return enumerationId_; }
    void GetLowResColorSample(float s, float t, float* color) const override;   // page
    void RecomputeStateSnapshots() override;                                    // page
    bool IsTranslucent() override;                                              // page
    bool IsAlphaTested() override;                                              // page
    bool IsVertexLit() override;                                                // page
    VertexFormat_t GetVertexFormat() const override;                            // page
    bool HasProxy() const override;                                             // page
    // Whether somebody can tell how often and in which order the proxies run (MaterialProxySet::repeatable). Game thread.
    bool countsProxies();
    // Both in one, for a caller that keeps the answer until proxyChanges() has another value. Game thread.
    enum class ProxyUse : uint8_t { None, Repeatable, Counted };
    ProxyUse proxyUse();
    static const std::atomic<uint32_t>& proxyChanges() { return s_proxyChanges; }
    bool UsesEnvCubemap() override;                                             // page
    bool NeedsTangentSpace() override;                                          // page
    bool NeedsPowerOfTwoFrameBufferTexture(bool checkThisFrame = true) override;   // page
    bool NeedsFullFrameBufferTexture(bool checkThisFrame = true) override;         // page
    bool NeedsSoftwareSkinning() override;                                      // page
    void AlphaModulate(float alpha) override;                                   // page
    void ColorModulate(float r, float g, float b) override;                     // page
    void SetMaterialVarFlag(uint32_t flag, bool on) override;                   // page
    bool GetMaterialVarFlag(uint32_t flag) const override;                      // page
    void GetReflectivity(MaterialVec3& reflectivity) override;                  // page
    bool GetPropertyFlag(int type) override;                                    // page
    bool IsTwoSided() override;                                                 // page
    void SetShader(const char* shaderName) override;                            // page
    int GetNumPasses() override;                                                // page
    int GetTextureMemoryBytes() override;                                       // page
    void Refresh() override;                                                    // page
    bool NeedsLightmapBlendAlpha() override;                                    // page
    bool NeedsSoftwareLighting() override;                                      // page
    int ShaderParamCount() const override;                                      // page
    IMaterialVar** GetShaderParams() override;                                  // page
    bool IsErrorMaterial() const override { return error_; }
    void SetUseFixedFunctionBakedLighting(bool enable) override;                // page
    float GetAlphaModulation() override;                                        // page
    void GetColorModulation(float* r, float* g, float* b) override;             // page
    MorphFormat_t GetMorphFormat() const override;                              // page
    IMaterialVar* FindVarFast(const char* name, unsigned int* token) override;
    // The client gives a material that outlived the Lua state its new parameters this way, when CreateMaterial names it again.
    void SetShaderAndParams(KeyValues* keyValues) override;                     // page
    const char* GetShaderName() const override;                                 // page
    void DeleteIfUnreferenced() override;
    bool IsSpriteCard() override;                                               // page
    void CallBindProxy(void* renderable) override;                              // page
    IMaterial* CheckProxyReplacement(void* renderable) override;                // page
    void RefreshPreservingMaterialVars() override;                              // page
    bool WasReloadedFromWhitelist() override;                                   // page
    bool IsPrecached() const override { settle(); return precached_; }
    void KeepVarsWhileReferenced() override { keepVars_ = true; }

    // ---- IMaterialInternal
    int GetReferenceCount() const override { return refCount_.load(std::memory_order_relaxed); }
    void SetEnumerationID(int id) override { enumerationId_ = id; }
    void SetNeedsWhiteLightmap(bool value) override;                            // page
    bool GetNeedsWhiteLightmap() const override;                                // page
    void Uncache(bool preserveVars = false) override;
    void Precache() override;
    bool PrecacheVars(KeyValues* keyValues = nullptr, KeyValues* patchKeyValues = nullptr, void* includes = nullptr,
                      int varFlags = 0) override;
    void ReloadTextures() override;                                             // page
    void SetMinLightmapPageID(int pageId) override { minLightmapPage_ = pageId; }
    void SetMaxLightmapPageID(int pageId) override { maxLightmapPage_ = pageId; }
    int GetMinLightmapPageID() const override { return minLightmapPage_; }
    int GetMaxLightmapPageID() const override { return maxLightmapPage_; }
    IShader* GetShader() const override;                                        // page
    bool IsPrecachedVars() const override { settle(); return precachedVars_; }
    void DrawMesh(VertexCompressionType_t compression) override;                // page
    VertexFormat_t GetVertexUsage() const override { return GetVertexFormat(); }   // page, through GetVertexFormat
    bool PerformDebugTrace() override;                                          // page
    bool NoDebugOverride() const override;                                      // page
    void ToggleSuppression() override;                                          // page
    bool IsSuppressed() const override;                                         // page
    void ToggleDebugTrace() override;                                           // page
    bool UseFog() const override;                                               // page
    void AddMaterialVar(IMaterialVar* var) override;
    ShaderRenderState_t* GetRenderState() override;                             // page
    bool IsManuallyCreated() const override { return manual_; }
    bool NeedsFixedFunctionFlashlight() const override;                         // page
    bool IsUsingVertexID() const override;                                      // page
    void MarkAsPreloaded(bool set) override { preloaded_ = set; }
    bool IsPreloaded() const override { return preloaded_; }
    void ArtificialAddRef() override { ++artificialRefs_; }
    void ArtificialRelease() override { --artificialRefs_; }
    void ReportVarChanged(IMaterialVar* var) override;                          // page
    uint32_t GetChangeID() const override;                                      // page
    bool IsTranslucentInternal(float alphaModulation) const override;           // page
    bool IsRealTimeVersion() const override { return true; }
    void ClearContextData() override {}
    // IsTranslucent, with what does not depend on $alpha remembered until a variable changes. Game thread.
    bool translucentNow();
    IMaterialInternal* GetRealTimeVersion() override { return this; }
    IMaterialInternal* GetQueueFriendlyVersion() override { return this; }
    void PrecacheMappingDimensions() override;                                  // page
    void FindRepresentativeTexture() override;                                  // page
    void DecideShouldReloadFromWhitelist(IFileList* filesToReload) override;    // page
    void ReloadFromWhitelistIfMarked() override;                                // page

private:
    // Waits for the load job when one is pending. The job's own thread is never made to wait for itself.
    void settle() const {
        if (loadPending()) awaitLoad();
    }
    // The load job's body (any thread, once at a time): reads the file when it is unread, builds the vars, initialises the shader.
    void load();
    // The vars, without the shader's initialisation: reads the file when it is unread. False when it cannot be read.
    bool readVars();
    // What stock's PrecacheVars (slot 64) does for the calls that begin with it: the vars are there afterwards, also for a material that
    // was uncached or whose load job was taken back before it ran. Threads as Precache.
    void completeVars();
    static void loadEntry(void* material) { static_cast<Material*>(material)->load(); }
    bool flag(uint32_t bit) const;
    bool hasPasses() const;
    bool lacksPasses() const;
    void becomeErrorShader(MaterialShaderRuntime& runtime);
    // A bit of $flags2 (the third shader parameter): what the shader's InitParams decided about the material.
    bool flag2(uint32_t bit) const;
    // The texture the material is sized and animated by (stock 0xE230): the first of $basetexture, $envmapmask, $bumpmap, $dudvmap
    // and $normalmap that holds one, else the error texture. Null while there is no device.
    g64tex::gmod::ITexture* representativeTexture() const;
    // Fixes what the material answers about its size, its frames and its reflectivity, once the shader has loaded the textures (stock's
    // Precache, 0x10EE0): a texture set on a variable later changes none of it before the material is precached again.
    void takeRepresentativeTexture();
    void releaseRepresentativeTexture();
    void setFlags(uint32_t flags);
    bool buildVars();
    // The keys of one section as vars. `over`: those of the shader's own section, read before the root's, which then keep to themselves.
    struct KeysRead {
        std::string firstText;               // the text of the first key read
        uint32_t flags = 0, overFlags = 0;   // flags set by the root's keys and by the section's
        std::vector<uint8_t> defined, over;  // by var: a key set it; the section's did
    };
    void readKeys(uint32_t section, bool over, KeysRead& read);
    // The section of the .vmt meant for `shader` on this machine ("LightmappedGeneric_DX9"), kNone without one (stock 0xDE30).
    uint32_t shaderSection(std::string_view shader) const;
    // The vars and the rectangle of a sub-rectangle .vmt, and its page (stock CMaterialSubRect::SetupMaterialVars, 0x15650,
    // and the mapping at the end of PrecacheVars, 0x15A5D).
    void buildSubRect(uint32_t root);
    void adoptPage(Material* page);
    void buildProxies();
    MaterialVar* addVar(std::unique_ptr<MaterialVar> var);
    MaterialVar* findOwnVar(std::string_view name) const;
    // The place of the variable with that symbol in the list, or of none: the size of the list.
    size_t findSymbol(uint16_t symbol) const;
    // A var every shader has, by its place in the parameter list; null while the material has no vars.
    MaterialVar* commonVar(size_t index) const;
    // What GetAlphaModulation answers, bit by bit.
    uint32_t alphaBits() const;
    void rebuildParamPointers();
    void closeBlockPool();
    // Empties the list of variables (Uncache).
    void discardVars();
    // The variable at `index` has another value: one with the change id `changeId`, or the next when no change was reported.
    void noteVarWritten(size_t index, uint32_t changeId) {
        if (index < varWrites_.size()) varWrites_[index] = changeId;
    }
    // What the recorded draw this thread is executing reads instead of the material's own; null outside one. The game thread may be
    // changing, uncaching or loading the material meanwhile, so nothing else of it is read then.
    const DrawValues* recordedValues() const {
        const DrawValues& values = drawValues();
        return (t_executesBuffer || inDrawRun()) && values.params ? &values : nullptr;
    }
    // Before the shader state is replaced or dropped, and the variables with it: the recorded draws keep the ones they have.
    void leaveStateToFrames();
    // Whether anything but recorded draws holds a reference.
    bool heldByGame() const { return GetReferenceCount() > frameReferences_; }

    // What every mesh of a model draw asks (holdsDraw, heldBind), on two cache lines beside each other.
    alignas(128) std::atomic<uint32_t> changeId_{0};
    uint16_t knownVarsFound_ = 0;
    bool translucentOpaque_ = false;          // whether the material is translucent at full $alpha
    bool tintMoved_ = false;                  // modulateUnreported wrote since the block was published
    std::optional<uint32_t> translucentAt_;   // the change id translucentOpaque_ was found at
    std::optional<uint32_t> modulationAt_;    // the change id at which modulation_ was written
    uint32_t lightmapAt_ = 0;
    uint32_t publishedChangeId_ = 0;
    const void* lightmapHeld_ = nullptr;
    VarBlock* publishedVars_ = nullptr;       // game thread; holds one reference
    float modulation_[4] = {};                // $color, NaN while only $alpha is known, and $alpha
    HeldBind heldBind_;
    std::optional<uint32_t> matrixReadAt_;    // the change id at which matrixRead_ was found (readsModelMatrix)
    bool matrixRead_ = true;
    static constexpr uint16_t kLightmapHeld = 0x8000;   // a bit of knownVarsFound_: lightmapHeld_ is the draw $lightmap was written for at lightmapAt_
    static constexpr uint16_t kSolidHeld = 0x4000;      // another: solid_ was found at solidAt_, with the shader state solidState_ and $alpha at solidAlpha_
    // $alpha is in the key by its value, as modulateUnreported moves it under the same change id.
    bool solid_ = false;
    uint32_t solidAt_ = 0, solidAlpha_ = 0;
    uint64_t solidState_ = 0;
    // Whether somebody keeps what proxyUse answered, and how often such an answer may have changed.
    std::atomic<bool> proxiesAsked_{false};
    static inline std::atomic<uint32_t> s_proxyChanges{1};
    void proxiesMayChange() {
        if (proxiesAsked_.load(std::memory_order_relaxed) && proxiesAsked_.exchange(false, std::memory_order_relaxed)) s_proxyChanges.fetch_add(1, std::memory_order_release);
    }

    MaterialDict& dict_;
    const std::shared_ptr<LoadTicket> ticket_;   // the load job; Idle for as long as nothing was requested
    std::string name_;
    std::string textureGroup_;
    std::string shaderName_;
    std::shared_ptr<const VmtDoc> source_;   // shared with a replacement being built
    uint32_t prefetchedAt_ = 0;
    std::unique_ptr<VmtDoc> prereadSource_;  // setPrereadSource's, until the load job takes it
    MaterialProxySet proxies_;
    std::vector<std::unique_ptr<MaterialVar>> vars_;
    std::vector<IMaterialVar*> paramPointers_;
    // Vars asked for by name very often: in vars_, once their bit in knownVarsFound_ is set; every change of vars_ clears the bits.
    enum class KnownVar : uint8_t { TreeSway, Lightmap, ShadowedMaterial, FirstEye, Count = FirstEye + 7 };   // at most 14: kSolidHeld and kLightmapHeld are the other bits
    MaterialVar* knownVar(KnownVar which);
    MaterialVar* knownVars_[static_cast<size_t>(KnownVar::Count)] = {};
    std::string shaderOverride_;
    uint32_t shaderSection_ = VmtDoc::kNone;   // in source_: its keys come before the root's
    std::vector<uint32_t> textNodes_;          // in source_: numbers that count as text (readKeys)
    bool shaderSectionNew_ = false;            // found for the shader the vars were last built for
    const ShaderDef* shaderDef_ = nullptr;
    RenderStateHolder renderState_;
    DrawValues drawValues_[kDrawSlots];   // by draw slot (draw_run.h)
    uint64_t lastQueuedFrame_ = ~0ull;
    int frameReferences_ = 0;     // keepForFrame's, of the reference count
    Material* varOwner_ = this;   // the owner the vars report to: a replacement's vars belong to the material they are built for
    std::unique_ptr<Material> replacement_;
    uint32_t replacementGeneration_ = 0;   // the change replacement_ was built for; 0 for none
    // Vars set on the material while replacements are built (watchVarChanges): the replacement gets their values when it goes in.
    static inline std::atomic<uint32_t> s_varWatch{0};             // which change is under way; 0 for none
    static inline std::atomic<std::thread::id> s_varWatchThread{};  // the game thread: only what it sets is kept
    uint32_t varsChangedFor_ = 0;
    std::vector<const IMaterialVar*> varsChanged_;
    static inline std::atomic<uint64_t> s_nextSerial{0};
    const uint64_t serial_ = s_nextSerial.fetch_add(1, std::memory_order_relaxed);
    float publishedTint_[4] = {};
    ShadowBlock shadowBlock_;
    std::shared_ptr<VarBlockPool> blockPool_;   // closed and dropped when the list of variables changes
    std::vector<uint32_t> varWrites_;   // while there is a pool, by variable: the change id its value came with (noteVarWritten)
    // A sub-rectangle's load job takes a reference on its page from a worker thread, while the game thread counts its own.
    std::atomic<int> refCount_{0};
    int artificialRefs_ = 0;
    // A sub-rectangle's page (one reference held) and its rectangle: the offset and scale in the page's texture coordinates, and
    // the size in texels ($Size) its mapping size answers with. Written by the load job, read after it.
    Material* page_ = nullptr;
    float pageOffset_[2] = {0.0f, 0.0f};
    float pageScale_[2] = {1.0f, 1.0f};
    float rectSize_[2] = {0.0f, 0.0f};
    // takeRepresentativeTexture's. The reflectivity stays from one precache to the next while $basetexture holds no texture.
    g64tex::gmod::ITexture* sizeTexture_ = nullptr;   // one reference held
    uint16_t mappingWidth_ = 0, mappingHeight_ = 0;
    float reflectivity_[3] = {0.2f, 0.2f, 0.2f};
    int enumerationId_ = 0;
    int minLightmapPage_ = 0;
    int maxLightmapPage_ = 0;
    // Counts var changes; a shader that sets a var while drawing reports it from the render thread, so it is atomic.
    uint16_t handle_ = 0xFFFF;
    bool manual_;
    bool error_ = false;
    bool unread_ = false;           // made for a file nobody has read yet (the load job reads it)
    bool failed_ = false;           // the file named by an unread material could not be read
    // What the file declares, for a thread that does not wait for the job.
    enum : uint8_t { kDeclarationsRead = 1, kDeclaresProxies = 2, kDeclaresSubRect = 4 };
    static uint8_t declaredIn(const VmtDoc& document);
    uint8_t pendingDeclares();
    std::atomic<uint8_t> declared_{0};
    bool onModel_ = false;
    bool declaresProxies_ = false;  // the .vmt has a "Proxies" block (HasProxy answers before the proxies are made)
    bool precached_ = false;
    bool precachedVars_ = false;
    bool shaderParamsInitialised_ = false;
    bool proxiesBuilt_ = false;   // game thread
    bool preloaded_ = false;
    bool suppressed_ = false;
    bool debugTrace_ = false;
    bool needsWhiteLightmap_ = false;
    bool keepVars_ = false;
};

static_assert(sizeof(Material) > 0);

}   // namespace g64ms
