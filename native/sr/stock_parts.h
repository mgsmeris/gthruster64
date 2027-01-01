// Internal to stock_services.cpp. The A2 services over the interfaces of any material system (g64ms::IMaterialSystem and its render context): what studiorender draws
// through when the material system has no studio services of its own, as it is with the stock materialsystem.dll. Every draw is carried out
// at the call, on the game thread, with the calls the stock studiorender makes (sr/context_stream.h), so the front records inline and
// the order of everything is the render context's.
#pragma once
#include "a2_api.h"
#include "a2_connect.h"
#include "context_stream.h"
#include "depth_materials.h"
#include "geometry_api.h"
#include "direct_path.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gmod/imaterialsystem.h"

namespace sr {

class StockFront final : public RenderFront, public GeometryService, private StreamHost {
public:
    explicit StockFront(g64ms::IMaterialSystem& system);
    ~StockFront() override;

    bool recordsAsynchronously() const override { return false; }
    void beginDraw() override;
    void endDraw() override;
    OrderedSlot reserveOrdered() override;
    BindToken prepareBind(void* material, void* proxyData, bool tinted) override;
    bool readsModelMatrix(void* material) override { return !plainBind_ || plainBind_->readsModelMatrix(material); }
    bool hasProxies(void* material) override;
    void runProxies(void* material, void* proxyData) override;
    bool bindRunsProxies() const override { return !plainBind_; }
    bool isTranslucent(void* material) override;
    void writeEyeVars(void* material, const EyeVars& vars) override;
    void writeEyeGlint(void* material, TextureHandle glint) override;
    bool takesGlint(void* material) override;
    bool modulate(void* material, const float* color, float alpha) override;
    void setLightmap(void* material, void* texture) override;
    void setShadowedMaterial(void* shadow, void* behind) override;
    void leaveBound(void* material) override;
    void* depthMaterial(void* behind, int type) override;
    float pixelWidthOfSphere(const float origin[3], float radius) override;
    void setAmbientCube(const Vec4* ambientCube) override;
    void setLocalLights(int lightCount, const LightDesc* lights) override;
    void* allocFrameData(size_t bytes, size_t alignment) override;
    SubStream* openSubStream(OrderedSlot slot) override;
    void closeSubStream(SubStream* stream) override;
    uint64_t recordingFrame() const override { return frame_; }
    uint64_t completedFrame() const override { return frame_; }

    GeometryHandle createGeometry(const GeometryDesc& desc, std::vector<uint8_t>&& blob) override;
    bool isResident(GeometryHandle handle) const override;
    void releaseGeometry(GeometryHandle handle) override;

private:
    struct Geometry;
    struct Prepared;
    struct Slot;
    class OpenStream;

    void bind(g64ms::IMatRenderContext& context, BindToken token, const DrawConstants& constants) override;
    void unbind(g64ms::IMatRenderContext& context) override;
    void drawGeometry(g64ms::IMatRenderContext& context, GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                      const ColorStream* colors, const FlexDraw* flex) override;
    g64ms::IMaterial* glintMaterial() override;
    void uploadGlintImage(TextureHandle texture, const uint8_t* image) override;

    void makeDepthMaterials();
    void forget(Prepared* prepared);
    void adopt(Geometry& geometry) const;
    void pumpPending() const;
    bool takesMorphs();
    ::IMesh* rangeMesh(g64ms::IMatRenderContext& context, Geometry& geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount);

    g64ms::IMaterialSystem& system_;
    const PlainBind* plainBind_;   // null: the game's material system, whose Bind runs the proxies
    std::thread::id gameThread_;
    uint64_t frame_ = 0;
    std::optional<bool> takesMorphs_;
    std::vector<Prepared*> pendingBinds_, spareBinds_;
    std::vector<std::unique_ptr<uint8_t[]>> frameData_;
    struct Outer {
        size_t binds, frameData;
    };
    std::vector<Outer> draws_;   // the draws under way, each with what was there before it: that belongs to those around it
    g64ms::IMaterial* glint_ = nullptr;
    Prepared* bound_ = nullptr;
    void* perMesh_ = nullptr;   // the material setShadowedMaterial or depthMaterial wrote last for a mesh; only compared
    DepthMaterials depth_;
    struct Saved;
    std::unique_ptr<Saved> saved_;
    mutable std::mutex mutex_;
    mutable std::vector<Geometry*> unbuilt_;
};

// The material lookups of the model build, and the decal substitution.
class StockMaterials final : public MaterialSource, public DecalMaterials {
public:
    explicit StockMaterials(g64ms::IMaterialSystem& system) : system_(system) {}
    // The studio services of our own material system, which loads materials in the background; without them every load is a wait.
    void setLoader(RenderFront* ours) { loader_ = ours; }
    MaterialInfo findMaterial(const char* path) override;
    MaterialInfo locateMaterial(const char* path) override;
    void* lookUp(const char* path) override;
    bool loading(void* material, bool start) override;
    MaterialInfo describe(void* material) override;
    void retain(void* material) override;
    void release(void* material) override;
    void reportMissing(const char* path, const char* prefix) override;
    void* modelMaterialOf(void* decalMaterial) override;

private:
    g64ms::IMaterialSystem& system_;
    RenderFront* loader_ = nullptr;
};

// The eye glint's textures.
class StockTextures final : public TextureService {
public:
    explicit StockTextures(g64ms::IMaterialSystem& system);
    ~StockTextures() override;
    TextureHandle createRenderTarget(const char* name, int width, int height) override;
    TextureHandle createProceduralTexture(const char* name, const char* textureGroup, int width, int height, uint32_t flags) override;
    void setRegenerator(TextureHandle texture, TextureFill* fill) override;
    void download(TextureHandle texture) override;
    TextureHandle findTexture(const char* name) override;
    bool drawsGlintTarget() const override;
    int width(TextureHandle texture) override;
    int height(TextureHandle texture) override;
    void retain(TextureHandle texture) override;
    void release(TextureHandle texture) override;

private:
    class Regenerator;
    g64ms::IMaterialSystem& system_;
    mutable void* hardware_ = nullptr;
    std::unordered_map<TextureHandle, std::unique_ptr<Regenerator>> regenerators_;
};

// The draws that need the game thread's context (debug quads, the client's meshes).
class StockDirectPath final : public DirectPath {
public:
    explicit StockDirectPath(g64ms::IMaterialSystem& system) : system_(system) {}
    void flush() override;
    void drawQuads(DebugMaterial material, const DebugQuad* quads, size_t count) override;
    void drawRenderMesh(void* mesh, void* material, void* proxyData, const BoneMatrix& meshToWorld) override;
    void setFlashlight(const ShadowState* flashlight) override;
    void* debugMaterial(DebugMaterial material) override;
    void loadDebugMaterials() override;
    void releaseDebugMaterials() override;

private:
    g64ms::IMaterialSystem& system_;
    std::vector<g64ms::IMaterial*> held_;
};

}   // namespace sr
