// The 53-slot object engine.dll and client.dll talk to (docs/studiorender-rewrite.md 1.1, 2): a thin front over the draw
// path. Each slot maps the stock calling convention onto the pieces below it:
//
//   DrawModelInfo / DrawModel arguments -> DrawArgs -> StudioDrawer (parallel recording)
//   slots 16-19, 27, 28, 33, 47-49      -> StudioContext (the immutable ContextBlock a draw snapshots)
//   slots 34-36                         -> DecalList (ordered operation log)
//   slots 39, 40                        -> the frame's shadow list
//   slots 37, 38                        -> lighting.h
//   debug draws, render mesh, stats     -> DirectPath, on the game thread, in call order
//
// Layout forced by the callers: the vtable (engine.dll, client.dll, GameUI, tools call by slot index), DrawModelInfo,
// DrawModelResults, StudioRenderConfig, LightDesc, ColorMeshInfo and the studiohwdata_t tree (gmod/studio_gmod.h).
// Everything between the front and the material system is ours.
#pragma once
#include "debug_draw.h"
#include "direct_path.h"
#include "draw_request.h"
#include "ext_interface.h"
#include "eye_glint.h"
#include "gmod/istudiorender_gmod.h"
#include "prop_pass.h"
#include "studio_cvars.h"
#include "triangles.h"

#include <deque>
#include <functional>
#include <memory>
#include <thread>
#include <optional>
#include <string>
#include <unordered_map>

namespace sr {

// Where the model files of a header come from (B2, the data cache). Game thread.
class ModelFileSource {
public:
    virtual ~ModelFileSource() = default;
    // The three files of the model whose in-memory header is `studioHdr`; `optimizedData` is the .vtx the engine handed to
    // LoadModel, or null when the caller has none (decals rebuild a model without a LoadModel call). `optimizedBytes` is its size, 0
    // when the caller does not know it.
    virtual bool inputs(const void* studioHdr, const void* optimizedData, size_t optimizedBytes, PrepareInputs* out) = 0;
    // IMDLCache::GetStudioHdr.
    virtual const void* studioHeader(MdlHandle handle) = 0;
    // IMDLCache::GetHardwareData: null while the model has no hardware data (not loaded, or its build is pending).
    virtual StudioHardwareData* hardwareData(MdlHandle handle) = 0;
    // Whether a null hardwareData stands for a mesh on its way rather than for a model without one.
    virtual bool loadingHardwareData(MdlHandle handle) { (void)handle; return false; }
    // The hardware data of the model with this header, loaded now when it is not there yet; null for a model without one.
    virtual StudioHardwareData* finishHardwareData(const void* studioHdr) { (void)studioHdr; return nullptr; }
};

struct FrontServices {
    RenderFront* front = nullptr;
    JobSystem* jobs = nullptr;
    MaterialSource* materials = nullptr;
    GeometryService* geometry = nullptr;
    ModelFileSource* files = nullptr;
    DirectPath* direct = nullptr;
    TextureService* textures = nullptr;             // the eye glint's textures; without it the glint is not created
    DecalMaterials* decalMaterials = nullptr;       // the `$modelmaterial` substitution; without it decals keep their material
    StudioDrawer::Mode mode = StudioDrawer::Mode::Parallel;
    int hardwareBones = kStockHardwareBones;
    std::function<void(const std::string&)> log;
    g64sdk::ICvar* cvar = nullptr;     // the engine console: the studio variables are registered with it on attach
    // Whether a static prop's colour meshes (its baked vertex lighting) are drawn: stock uses them only while the hardware config
    // reports colour on a second stream (studiorender.dll 0x14121). Unset: they are drawn.
    std::function<bool()> colorMeshesUsed;
    // gfx_unlimited_distance (lod.h): static props far away take lower LODs, and those covering less than a pixel are not drawn.
    // Asked per draw, since it follows client.dll's far-view patch, which goes in only once client.dll is loaded and is refused
    // on an unknown build. Unset: off.
    std::function<bool()> farView;
};

// Obtains the services from the factory the engine hands to Connect (A2's G64MaterialSystem001, B2's data cache).
class ServiceProvider {
public:
    virtual ~ServiceProvider() = default;
    virtual bool connect(CreateInterfaceFn factory, FrontServices* services) = 0;
    virtual void disconnect() = 0;
};

class StudioRenderFront final : public IStudioRenderGMod {
public:
    explicit StudioRenderFront(ServiceProvider* provider) : provider_(provider) {}
    ~StudioRenderFront() override = default;

    // Connect() does this with what the provider returns; tests call it with fakes.
    void attach(const FrontServices& services);
    bool attached() const { return drawer_.has_value(); }

    // What QueryInterface answers under G64StudioRender001, connected or not.
    g64dc::ext::IG64StudioRender& extension() { return extension_; }

    // The context the draws snapshot, for the tests.
    const StudioContext& context() const { return context_; }
    size_t shadowCount() const { return shadows_.size(); }
    size_t retiredModels() const { return retired_.pending(); }
    size_t pendingMaterialLists() const { return pendingMaterials_.size(); }
    // Whether the model of a decal list is still loaded (false for a list whose model was unloaded, or for a handle that is not one).
    bool decalListLoaded(DecalHandle handle) const { const auto list = decalListOf(handle); return list && list->model(); }
    EyeGlint* eyeGlint() { return glint_.get(); }
    StudioCvars& cvars() { return cvars_; }

    // The static prop pass of propdraw.h (prop_pass.h): the pass asks propHidden about all of them first; the draw asks
    // again only where the answer may have come in between (RenderFront::hidesLate).
    void beginPropPass() { services_->front->beginPropPass(); }
    void endPropPass() { services_->front->endPropPass(); }
    bool overridden() const;
    PropPass::Proxies propProxies(const void* hardwareData) const;
    bool propHoldsWhite(const void* hardwareData, int skin) const;
    void passPropBy(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags);
    bool propHidden(const void* hardwareData, const Matrix3x4& modelToWorld) const;
    void drawVisibleProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags);

    bool Connect(CreateInterfaceFn factory) override;
    void Disconnect() override;
    void* QueryInterface(const char* interfaceName) override;
    int Init() override;
    void Shutdown() override;
    void BeginFrame() override;
    void EndFrame() override;
    void MatStub(MaterialSystem* materialSystem) override;
    void UpdateConfig(const StudioRenderConfig& config) override;
    void GetCurrentConfig(StudioRenderConfig& config) override;
    bool LoadModel(void* studioHdr, void* vtxData, StudioHardwareData* hardwareData) override;
    void UnloadModel(StudioHardwareData* hardwareData) override;
    void RefreshStudioHdr(void* studioHdr, StudioHardwareData* hardwareData) override;
    void SetEyeViewTarget(const void* studioHdr, int bodyIndex, const Vec3& worldPosition) override;
    int GetNumAmbientLightSamples() override;
    const Vec3* GetAmbientLightDirections() override;
    void SetAmbientLightColorsVec3(const Vec3* colors) override;
    void SetAmbientLightColorsVec4(const Vec4* colors) override;
    void SetLocalLights(int numLights, const LightDesc* lights) override;
    void SetViewState(const Vec3& origin, const Vec3& right, const Vec3& up, const Vec3& planeNormal) override;
    void LockFlexWeights(int weightCount, float** flexWeights, float** flexDelayedWeights) override;
    void UnlockFlexWeights() override;
    Matrix3x4* LockBoneMatrices(int boneCount) override;
    void UnlockBoneMatrices() override;
    int GetNumLods(const StudioHardwareData& hardwareData) const override;
    float GetLodSwitchValue(const StudioHardwareData& hardwareData, int lod) const override;
    void SetLodSwitchValue(StudioHardwareData& hardwareData, int lod, float switchValue) override;
    void SetColorModulation(const float* color) override;
    void SetAlphaModulation(float alpha) override;
    void DrawModel(DrawModelResults* results, const DrawModelInfo& info, Matrix3x4* boneToWorld, float* flexWeights,
                   float* flexDelayedWeights, const Vec3& modelOrigin, int flags) override;
    void DrawModelStaticProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) override;
    void DrawStaticPropDecals(const DrawModelInfo& info, const Matrix3x4& modelToWorld) override;
    void DrawStaticPropShadows(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) override;
    void ForcedMaterialOverride(Material* material, OverrideType type) override;
    DecalHandle CreateDecalList(StudioHardwareData* hardwareData) override;
    void DestroyDecalList(DecalHandle handle) override;
    void AddDecal(DecalHandle handle, void* studioHdr, Matrix3x4* boneToWorld, const void* ray, const Vec3& decalUp,
                  Material* decalMaterial, float radius, int body, bool noPokethru, int maxLodToDecal, float scaleX, float scaleY) override;
    void ComputeLighting(const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point, const Vec3& normal, Vec3& lighting) override;
    void ComputeLightingConstDirectional(const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point, const Vec3& normal,
                                         Vec3& lighting, float directionalAmount) override;
    void AddShadow(Material* material, ProxyData proxyData, FlashlightState* flashlightState, Matrix4x4* worldToTexture, Texture* flashlightDepthTexture) override;
    void ClearAllShadows() override;
    int ComputeModelLod(StudioHardwareData* hardwareData, float unitSphereSize, float* metric) override;
    void GetPerfStats(DrawModelResults* results, const DrawModelInfo& info, UtlBuffer* spewBuffer) const override;
    void GetTriangles(const DrawModelInfo& info, Matrix3x4* boneToWorld, GetTrianglesOutput& out) override;
    int GetMaterialList(void* studioHdr, int count, Material** materials) override;
    int GetMaterialListFromBodyAndSkin(MdlHandle studio, int skin, int body, int count, Material** materials) override;
    void DrawModelArray(const DrawModelInfo& info, int arrayCount, ModelArrayInstance* instances, int instanceStride, int flags) override;
    void SetModelMaterialOverride(Material* material) override;
    void ForcedMaterialOverrideByIndex(int index, Material* material, bool flag) override;
    void ResetMaterialOverridesByIndex() override;
    void SetRenderMeshCount(int count) override;
    void SetRenderMesh(int index, Mesh* mesh, Material* material, const Matrix4x4& matrix) override;

private:
    static constexpr int kMaxRenderMeshes = 4;

    struct RenderMesh {
        void* mesh = nullptr;
        void* material = nullptr;
        Matrix4x4 matrix = {};
    };

    // The materials of a model whose mesh is on its way, by texture of its .mdl, as far as they were asked for: those the finished model
    // will hold. Each is retained while it is here.
    struct PendingMaterials {
        const void* studioHdr = nullptr;
        std::vector<std::optional<void*>> materials;
    };

    // The frame data the last LockBoneMatrices or LockFlexWeights gave out, until a draw takes it.
    struct LockedBlock {
        const void* first = nullptr;
        const void* second = nullptr;   // the delayed flex weights
        int count = 0;
        uint64_t serial = 0;            // RenderFront::frameDataSerial() then

        // What DrawArgs::bonesLentAt and flexesLentAt take: the serial for a draw of `needed` elements from the block, else 0. Without
        // the second array a draw reads the first alone.
        uint64_t lentTo(const void* drawn, const void* drawnSecond, int needed) const {
            return drawn && drawn == first && (!drawnSecond || drawnSecond == second) && needed <= count ? serial : 0;
        }
    };

    PendingMaterials& pendingMaterialsOf(MdlHandle handle, const void* studioHdr, int numTextures);
    void* pendingMaterial(PendingMaterials& pending, const MdlView& mdl, int texture);
    void releaseMaterials(PendingMaterials& pending);
    void releaseArrivedMaterials(bool all);
    LightingState decalLightingOf(const DrawModelInfo& info) const;
    DrawArgs argsFor(const DrawModelInfo& info, StudioHardwareData* hardware, const BoneMatrix* bones, int numBones, int flags, uint32_t passes) const;
    uint32_t passesFor(const DrawModelInfo& info, int flags) const;
    // The draws that are not the model's own meshes, with what follows them: the debug shapes and the client's meshes. False for any other.
    bool drawDirect(const DrawModelInfo& info, const BoneMatrix* bones, int numBones, int flags, bool staticProp);
    void drawDebugShapes(const DrawModelInfo& info, const BoneMatrix* bones, int numBones, int mode);
    void drawStaticProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags, uint32_t passes, bool mayBeHidden = true, bool runsProxies = true);
    bool placeFarProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, uint32_t* passes, int* lod) const;
    bool hiddenByOccluders(const void* hardwareData, const Matrix3x4& modelToWorld, uint32_t passes) const;
    bool entityHiddenByOccluders(const DrawModelInfo& info, const BoneMatrix* bones, const float* flexWeights, const float* flexDelayedWeights) const;
    bool drawsPastDepth(const HardwareModel& model) const;
    bool staticPropDrawsPastDepth(HardwareModel* model) const;
    bool overridesDrawPastDepth() const;
    bool pictureOf(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags, PropPicture* picture) const;
    std::shared_ptr<DecalList> decalListOf(void* handle) const;
    bool ensureDecalGeometry(HardwareModel& model, const void* studioHdr);
    bool ensureTriangleGeometry(HardwareModel& model, const void* studioHdr);
    void report(const std::string& message) const;
    void flushUnframedDraws();

    ServiceProvider* provider_;
    std::optional<FrontServices> services_;
    const std::atomic<uint32_t>* proxyChanges_ = nullptr;   // the front's; set by attach
    StudioCvars cvars_;
    std::unique_ptr<EyeGlint> glint_;
    std::optional<StudioDrawer> drawer_;
    std::thread::id gameThread_;   // set by attach
    std::optional<ModelBuildService> build_;
    StudioRenderExt extension_;
    std::unordered_map<MdlHandle, PendingMaterials> pendingMaterials_;
    StudioContext context_;
    RetireList retired_;
    LockedBlock lockedBones_, lockedFlexes_;
    bool inFrame_ = false;                      // between BeginFrame and EndFrame

    std::vector<ShadowCaster> shadows_;
    std::unordered_map<void*, std::shared_ptr<DecalList>> decalLists_;
    DecalRegistry decals_;
    EngineAllocator triangleMemory_;
    int renderMeshCount_ = 0;
    RenderMesh renderMeshes_[kMaxRenderMeshes];
};

}   // namespace sr
