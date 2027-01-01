#include "stock_parts.h"
#include "draw_vars.h"
#include "eyes.h"

#include <algorithm>
#include <cstring>

#include "KeyValues.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imesh.h"
#include "mathlib/vmatrix.h"
#include "tier0/dbg.h"

#include "../render/textures/gmod_interfaces.h"

namespace sr {

namespace {

using g64ms::IMaterial;
using g64ms::IMaterialVar;

constexpr char kGlintMaterialName[] = "___glintbuildmaterial";
constexpr char kGlintShader[] = "EyeGlint";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
constexpr char kModelTextureGroup[] = "Model textures";
constexpr int kOnAModel = 1;   // FindMaterialEx's context for a model's material (stock studiorender 0x624F6, 0x62570)
constexpr char kDecalTextureGroup[] = "Decal textures";
constexpr char kModelMaterialVar[] = "$modelmaterial";
constexpr char kClientShaderVar[] = "$clientShader";
constexpr char kMouthShader[] = "MouthShader";
constexpr char kBumpmapVar[] = "$bumpmap";
constexpr char kPhongVar[] = "$phong";
constexpr int kGlintTargetDxLevel = 90;
constexpr int kBgra8888 = 12;                       // ImageFormat of the glint textures
constexpr int kRenderTargetTextureFlags = 0xC;      // TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT
constexpr uint32_t kMaterialVarNoDecal = MATERIAL_VAR_SUPPRESS_DECALS;
constexpr int kQuadVertices = 4;
constexpr int kQuadIndices = 6;
constexpr uint16_t kQuadCorners[kQuadIndices] = {0, 1, 2, 0, 2, 3};
constexpr char kDebugMaterialPaths[][40] = {"debug/modelstats", "debug/debugmrmwireframe", "debug/debugmrmwireframezbuffer", "debug/debugmodelbones",
                                            "debug/debugsolidmodelhulls"};
// What stock looks up at its start, in its order (0x5CB30); debug/modelstats it looks up at the draw (0x5ADD3).
constexpr const char* kMaterialsAtStart[] = {"debug/debugmrmwireframe", "debug/debugmrmwireframezbuffer", "debug/debugmrmnormals", "debug/debugvertexcolor",
                                             "debug/debugtranslucentmodelhulls", "debug/debugsolidmodelhulls", "debug/additivevertexcolorvertexalpha",
                                             "debug/debugmodelbones", "debug/env_cubemap_model", "debug/debugworldwireframe"};
constexpr char kDebugTextureGroup[] = "Other textures";

// The part of the draw's constants a host puts on the material for the draw and takes off again afterwards.
struct VarBackup {
    IMaterialVar* var = nullptr;
    float values[4] = {};
    int count = 0;
    g64ms::ITexture* texture = nullptr;
    bool isTexture = false;
};

}   // namespace

struct StockFront::Saved {
    float color[3] = {1, 1, 1};
    float alpha = 1;
    bool colorChanged = false;
    std::vector<VarBackup> vars;
};

struct StockFront::Prepared {
    IMaterial* material = nullptr;
    void* proxyData = nullptr;
    void* values = nullptr;   // PlainBind::keepValues, for a material whose values may be another mesh's by the time this one is drawn
    // The same for the game's material system, of a shadow's material only: what stood behind this bind's mesh, as all binds of a draw are prepared before the first is carried out.
    IMaterialVar* shadowedVar = nullptr;
    IMaterial* shadowed = nullptr;
};

struct StockFront::Slot {
    std::vector<Prepared*> binds;
    std::unique_ptr<OpenStream> stream;
};

class StockFront::OpenStream final : public ContextStream {
public:
    OpenStream(g64ms::IMatRenderContext& context, StreamHost& host, Slot& slot) : ContextStream(context, host), slot_(slot) {}
    Slot& slot() { return slot_; }

private:
    Slot& slot_;
};

// One geometry: its vertices and indices as packed, and the meshes of the ranges drawn from it so far.
struct StockFront::Geometry {
    GeometryDesc desc;
    std::vector<uint8_t> blob;
    struct Range {
        uint32_t baseVertex, firstIndex, indexCount;
        ::IMesh* mesh;
    };
    std::vector<Range> ranges;
    std::vector<::IMorph*> morphs;   // one per GeometryDesc::morphs entry, made at its first flexed draw; null before and where it could not be made
    std::atomic<bool> resident{false};
};

StockFront::StockFront(g64ms::IMaterialSystem& system)
    : system_(system), plainBind_(static_cast<const PlainBind*>(system.QueryInterface(kPlainBindName))), gameThread_(std::this_thread::get_id()), saved_(std::make_unique<Saved>()) {}

StockFront::~StockFront() {
    for (Prepared* prepared : pendingBinds_) forget(prepared);
    for (Prepared* prepared : spareBinds_) delete prepared;
    depth_.release();
    if (glint_) glint_->DecrementReferenceCount();
}

void StockFront::forget(Prepared* prepared) {
    if (prepared->values) plainBind_->dropValues(plainBind_->system, prepared->values);
    spareBinds_.push_back(prepared);
}

void StockFront::makeDepthMaterials() {
    if (depth_.made()) return;
    depth_.make([this](const DepthMaterials::Kind& kind) {
        auto* tree = new ::KeyValues(DepthMaterials::kShader);
        kind.keys([tree](const char* key, int value) { tree->SetInt(key, value); });
        return system_.CreateMaterial(kind.name().c_str(), reinterpret_cast<g64ms::KeyValues*>(tree));
    });
}

void* StockFront::depthMaterial(void* behind, int type) {
    auto& mesh = *static_cast<IMaterial*>(behind);
    if ((mesh.IsTranslucent() && !mesh.IsAlphaTested()) || mesh.GetMaterialVarFlag(MATERIAL_VAR_NO_DRAW)) return nullptr;
    makeDepthMaterials();
    perMesh_ = depth_.standFor(mesh, static_cast<OverrideType>(type), [](IMaterial&) {});
    return perMesh_;
}

void StockFront::beginDraw() { draws_.push_back({pendingBinds_.size(), frameData_.size()}); }

void StockFront::endDraw() {
    // What was allocated between draws goes with the outermost one.
    frameData_.resize(draws_.size() > 1 ? draws_.back().frameData : 0);
    draws_.pop_back();
}

OrderedSlot StockFront::reserveOrdered() {
    pumpPending();
    makeDepthMaterials();
    auto* slot = new Slot;
    const auto own = pendingBinds_.begin() + static_cast<ptrdiff_t>(draws_.empty() ? 0 : draws_.back().binds);
    slot->binds.assign(own, pendingBinds_.end());
    pendingBinds_.erase(own, pendingBinds_.end());
    return reinterpret_cast<OrderedSlot>(slot);
}

BindToken StockFront::prepareBind(void* material, void* proxyData, bool) {
    if (spareBinds_.empty()) spareBinds_.push_back(new Prepared);
    Prepared* prepared = spareBinds_.back();
    spareBinds_.pop_back();
    *prepared = Prepared{static_cast<IMaterial*>(material), proxyData};
    if (plainBind_) {
        if (material == perMesh_ || prepared->material->HasProxy()) prepared->values = plainBind_->keepValues(plainBind_->system, material);
    } else if (material == perMesh_) {
        prepared->shadowedVar = shadowedMaterialVar(*prepared->material);
        if (prepared->shadowedVar) prepared->shadowed = prepared->shadowedVar->GetMaterialValue();
    }
    pendingBinds_.push_back(prepared);
    return {reinterpret_cast<uint64_t>(prepared)};
}

bool StockFront::hasProxies(void* material) { return static_cast<IMaterial*>(material)->HasProxy(); }
void StockFront::runProxies(void* material, void* proxyData) { static_cast<IMaterial*>(material)->CallBindProxy(proxyData); }
bool StockFront::isTranslucent(void* material) { return static_cast<IMaterial*>(material)->IsTranslucent(); }

static g64ms::IMaterialVar* eyeVar(void* material, EyeVar which) {
    static unsigned int tokens[std::size(kEyeVarNames)] = {};
    const size_t index = static_cast<size_t>(which);
    return static_cast<IMaterial*>(material)->FindVarFast(kEyeVarNames[index], &tokens[index]);
}

void StockFront::writeEyeVars(void* material, const EyeVars& vars) {
    storeEyeVars(vars, [material](EyeVar which) { return eyeVar(material, which); });
}
void StockFront::writeEyeGlint(void* material, TextureHandle glint) {
    if (g64ms::IMaterialVar* var = eyeVar(material, EyeVar::Glint)) var->SetTextureValue(static_cast<g64ms::ITexture*>(glint));
}

bool StockFront::takesGlint(void* material) { return eyeVar(material, EyeVar::Glint) != nullptr; }

void StockFront::setLightmap(void* material, void* texture) {
    if (plainBind_) return plainBind_->setLightmap(plainBind_->system, material, texture);
    static unsigned int token = 0;
    if (IMaterialVar* var = static_cast<IMaterial*>(material)->FindVarFast("$lightmap", &token))
        storeLightmap(*var, static_cast<g64ms::ITexture*>(texture), [&](const char* name) { return system_.FindTexture(name, kLightmapGroup, true, 0); });
}

void StockFront::setShadowedMaterial(void* shadow, void* behind) {
    if (IMaterialVar* var = shadowedMaterialVar(*static_cast<IMaterial*>(shadow))) var->SetMaterialValue(cutsShadow(static_cast<IMaterial*>(behind)));
    perMesh_ = shadow;
}

// The draws are carried out by now, but the last mesh stock binds may be one that is not drawn.
void StockFront::leaveBound(void* material) {
    g64ms::IMatRenderContext* context = system_.GetRenderContext();
    if (plainBind_ && context->GetCurrentMaterial() != material) plainBind_->bind(plainBind_->system, context, material, nullptr, nullptr);
}

bool StockFront::modulate(void* handle, const float* color, float alpha) {
    auto* material = static_cast<IMaterial*>(handle);
    material->AlphaModulate(alpha);
    if (color) material->ColorModulate(color[0], color[1], color[2]);
    return material->HasProxy();
}

float StockFront::pixelWidthOfSphere(const float origin[3], float radius) {
    return system_.GetRenderContext()->ComputePixelWidthOfSphere(Vector(origin[0], origin[1], origin[2]), radius);
}

void StockFront::setAmbientCube(const Vec4* ambientCube) { ContextStream::setAmbientCube(*system_.GetRenderContext(), ambientCube); }
void StockFront::setLocalLights(int lightCount, const LightDesc* lights) { ContextStream::setLocalLights(*system_.GetRenderContext(), lightCount, lights); }

void* StockFront::allocFrameData(size_t bytes, size_t alignment) {
    // Draws are carried out where they are recorded, so the memory is needed until the current draw ends (endDraw).
    frameData_.push_back(std::make_unique<uint8_t[]>(bytes + alignment));
    const uintptr_t address = reinterpret_cast<uintptr_t>(frameData_.back().get());
    return reinterpret_cast<void*>((address + alignment - 1) & ~(static_cast<uintptr_t>(alignment) - 1));
}

SubStream* StockFront::openSubStream(OrderedSlot slotId) {
    auto* slot = reinterpret_cast<Slot*>(slotId);
    StreamHost& host = *this;
    slot->stream.reset(new OpenStream(*system_.GetRenderContext(), host, *slot));
    return slot->stream.get();
}

void StockFront::closeSubStream(SubStream* stream) {
    Slot* slot = &static_cast<OpenStream*>(stream)->slot();
    slot->stream.reset();
    for (Prepared* prepared : slot->binds) forget(prepared);
    delete slot;
    ++frame_;
}

void StockFront::bind(g64ms::IMatRenderContext& context, BindToken token, const DrawConstants& constants) {
    auto* prepared = reinterpret_cast<Prepared*>(token.value);
    IMaterial* material = prepared->material;
    bound_ = prepared;
    saved_->vars.clear();
    saved_->colorChanged = false;
    if (prepared->values) return plainBind_->bind(plainBind_->system, &context, material, prepared->values, constants.glint);
    // The proxies come after the modulation, which modulate has written.
    if (constants.modulated() && !material->HasProxy()) {
        material->GetColorModulation(&saved_->color[0], &saved_->color[1], &saved_->color[2]);
        saved_->alpha = material->GetAlphaModulation();
        saved_->colorChanged = true;
        material->ColorModulate(constants.color[0], constants.color[1], constants.color[2]);
        material->AlphaModulate(constants.color[3]);
    }
    const auto setVector = [&](const char* name, const float* values, int count) {
        bool found = false;
        IMaterialVar* var = material->FindVar(name, &found, false);
        if (!found || !var) return;
        VarBackup backup;
        backup.var = var;
        backup.count = (std::min)(var->VectorSizeInternal(), 4);
        var->GetVecValueInternalCopy(backup.values, backup.count);
        saved_->vars.push_back(backup);
        var->SetVecValue(values, count);
    };
    if (constants.hasEye) {
        setVector("$eyeorigin", constants.eye.origin, 3);
        setVector("$irisu", constants.eye.irisU, 4);
        setVector("$irisv", constants.eye.irisV, 4);
    }
    if (constants.glint) {
        bool found = false;
        IMaterialVar* var = material->FindVar("$glint", &found, false);
        if (found && var) {
            VarBackup backup;
            backup.var = var;
            backup.isTexture = true;
            // A var that is no texture yet answers GetTextureValue with the error texture; null puts it back as it was.
            backup.texture = var->type() == g64ms::MATERIAL_VAR_TYPE_TEXTURE ? var->GetTextureValue() : nullptr;
            saved_->vars.push_back(backup);
            var->SetTextureValue(static_cast<g64ms::ITexture*>(constants.glint));
        }
    }
    if (prepared->shadowedVar) prepared->shadowedVar->SetMaterialValue(prepared->shadowed);
    if (plainBind_) plainBind_->bind(plainBind_->system, &context, material, nullptr, nullptr);
    else context.Bind(material, prepared->proxyData);
}

void StockFront::unbind(g64ms::IMatRenderContext&) {
    if (bound_ && bound_->values) plainBind_->unbind(plainBind_->system, bound_->material);
    if (saved_->colorChanged && bound_) {
        bound_->material->ColorModulate(saved_->color[0], saved_->color[1], saved_->color[2]);
        bound_->material->AlphaModulate(saved_->alpha);
    }
    for (const VarBackup& backup : saved_->vars) {
        if (backup.isTexture) backup.var->SetTextureValue(backup.texture);
        else backup.var->SetVecValue(backup.values, backup.count);
    }
    saved_->vars.clear();
    saved_->colorChanged = false;
    bound_ = nullptr;
}

g64ms::IMaterial* StockFront::glintMaterial() {
    if (glint_) return glint_;
    // Stock builds it the same way: a tree with the shader's name as the root and no keys.
    auto* tree = new ::KeyValues(kGlintShader);
    glint_ = system_.CreateMaterial(kGlintMaterialName, reinterpret_cast<g64ms::KeyValues*>(tree));
    return glint_;
}

void StockFront::uploadGlintImage(TextureHandle texture, const uint8_t* image) {
    (void)texture;
    (void)image;
}

// ---- geometry

GeometryHandle StockFront::createGeometry(const GeometryDesc& desc, std::vector<uint8_t>&& blob) {
    auto* geometry = new Geometry;
    geometry->desc = desc;
    geometry->blob = std::move(blob);
    if (std::this_thread::get_id() == gameThread_) {
        geometry->resident.store(true, std::memory_order_release);
    } else {
        std::lock_guard<std::mutex> lock(mutex_);
        unbuilt_.push_back(geometry);
    }
    return reinterpret_cast<GeometryHandle>(geometry);
}

void StockFront::pumpPending() const {
    std::vector<Geometry*> ready;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready.swap(unbuilt_);
    }
    for (Geometry* geometry : ready) geometry->resident.store(true, std::memory_order_release);
}

bool StockFront::isResident(GeometryHandle handle) const {
    if (std::this_thread::get_id() == gameThread_) pumpPending();
    return reinterpret_cast<const Geometry*>(handle)->resident.load(std::memory_order_acquire);
}

void StockFront::releaseGeometry(GeometryHandle handle) {
    auto* geometry = reinterpret_cast<Geometry*>(handle);
    g64ms::IMatRenderContext* context = system_.GetRenderContext();
    for (const Geometry::Range& range : geometry->ranges) context->DestroyStaticMesh(range.mesh);
    for (::IMorph* morph : geometry->morphs) {
        if (morph) context->DestroyMorph(morph);
    }
    delete geometry;
}

// A static mesh holds the vertices a range reaches, so its indices are the geometry's own; the stock material system has no base vertex.
::IMesh* StockFront::rangeMesh(g64ms::IMatRenderContext& context, Geometry& geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount) {
    for (const Geometry::Range& range : geometry.ranges) {
        if (range.baseVertex == baseVertex && range.firstIndex == firstIndex && range.indexCount == indexCount) return range.mesh;
    }
    const GeometryDesc& desc = geometry.desc;
    const auto* indices = reinterpret_cast<const uint16_t*>(geometry.blob.data() + desc.indexOffset) + firstIndex;
    const uint32_t vertexCount = *std::max_element(indices, indices + indexCount) + 1u;
    // The exact-format flag keeps the vertex size the packer's layout has.
    constexpr g64ms::VertexFormat_t kExactFormat = VERTEX_FORMAT_USE_EXACT_FORMAT;
    ::IMesh* mesh = context.CreateStaticMesh(desc.layout.format | kExactFormat, kModelTextureGroup);
    MeshDesc_t locked;
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    mesh->LockMesh(static_cast<int>(vertexCount), static_cast<int>(indexCount), locked);
    if (static_cast<uint32_t>(locked.m_ActualVertexSize) == desc.layout.stride && locked.m_pPosition && locked.m_pIndices) {
        std::memcpy(locked.m_pPosition, geometry.blob.data() + static_cast<size_t>(baseVertex) * desc.layout.stride, static_cast<size_t>(vertexCount) * desc.layout.stride);
        std::memcpy(locked.m_pIndices, indices, static_cast<size_t>(indexCount) * sizeof(uint16_t));
        mesh->UnlockMesh(static_cast<int>(vertexCount), static_cast<int>(indexCount), locked);
    } else {
        mesh->UnlockMesh(0, 0, locked);
        context.DestroyStaticMesh(mesh);
        mesh = nullptr;
    }
    geometry.ranges.push_back({baseVertex, firstIndex, indexCount, mesh});
    return mesh;
}

// The game's material system has no accumulator for morphs, and divides by its height, when the renderer reports slow vertex textures: stock
// flexes on the CPU then (0x64280, 0x60BE0, 0xDE20). Asked at the first flexed draw, when the device is there.
bool StockFront::takesMorphs() {
    if (!takesMorphs_) {
        int code = 0;
        auto* hardware = static_cast<IMaterialSystemHardwareConfig*>(system_.GetHardwareConfig(kHardwareConfigInterface, &code));
        takesMorphs_ = hardware && hardware->HasFastVertexTextures();
        if (!*takesMorphs_) Warning("studiorender: the renderer has no fast vertex textures, models are drawn without their flexes\n");
    }
    return *takesMorphs_;
}

void StockFront::drawGeometry(g64ms::IMatRenderContext& context, GeometryHandle handle, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                              const ColorStream* colors, const FlexDraw* flex) {
    auto* geometry = reinterpret_cast<Geometry*>(handle);
    ::IMesh* mesh = rangeMesh(context, *geometry, baseVertex, firstIndex, indexCount);
    if (!mesh) return;
    // A flexed range: its mesh holds the range's vertices from the first, so the vertex ids the shader reads are the morph's own.
    bool morphBound = false;
    if (flex && takesMorphs()) {
        const std::vector<RangeMorph>& ranges = geometry->desc.morphs;
        geometry->morphs.resize(ranges.size(), nullptr);
        for (size_t i = 0; i < ranges.size(); ++i) {
            if (ranges[i].baseVertex != baseVertex) continue;
            const size_t group = flex->find(handle, ranges[i].group);
            if (group == flex->groups.size()) break;
            if (!geometry->morphs[i]) geometry->morphs[i] = createRangeMorph(context, ranges[i]);
            if (!geometry->morphs[i]) break;
            bindRangeMorph(context, geometry->morphs[i], ranges[i], flex->weightsOf(flex->groups[group]));
            morphBound = true;
            break;
        }
    }
    // The range's mesh starts at the group's first vertex, where the colour stream of the prop starts too.
    ::IMesh* colorMesh = colors ? static_cast<::IMesh*>(colors->mesh) : nullptr;
    if (colorMesh) mesh->SetColorMesh(colorMesh, colors->vertexOffsetInBytes);
    mesh->Draw(0, static_cast<int>(indexCount));
    if (colorMesh) mesh->SetColorMesh(nullptr, 0);
    if (morphBound) unbindRangeMorph(context);
}

// ---- materials

// At full alpha: $alpha holds what the last draw of any model with the material left there, and a draw writes its own first.
static bool translucentAtFullAlpha(IMaterial& material) {
    const float alpha = material.GetAlphaModulation();
    if (alpha >= 1.0f) return material.IsTranslucent();
    material.AlphaModulate(1.0f);
    const bool translucent = material.IsTranslucent();
    material.AlphaModulate(alpha);
    return translucent;
}

MaterialInfo StockMaterials::findMaterial(const char* path) {
    return describe(system_.FindMaterialEx(path, kModelTextureGroup, kOnAModel, false, nullptr));
}

// Whether a material is the error material is known from the lookup: a file that is there never becomes it.
MaterialInfo StockMaterials::locateMaterial(const char* path) {
    if (!loader_) return findMaterial(path);
    MaterialInfo info;
    info.material = lookUp(path);
    if (info.material) loader_->loadAhead(info.material);
    info.isError = !info.material || static_cast<IMaterial*>(info.material)->IsErrorMaterial();
    return info;
}

void* StockMaterials::lookUp(const char* path) {
    return loader_ ? system_.FindMaterialEx(path, kModelTextureGroup, kOnAModel, false, nullptr) : nullptr;
}

bool StockMaterials::loading(void* material, bool start) { return loader_ && loader_->materialLoading(material, start); }
void StockMaterials::retain(void* material) { static_cast<IMaterial*>(material)->IncrementReferenceCount(); }
void StockMaterials::release(void* material) { static_cast<IMaterial*>(material)->DecrementReferenceCount(); }

// Waits for the material's load.
MaterialInfo StockMaterials::describe(void* object) {
    auto* material = static_cast<IMaterial*>(object);
    MaterialInfo info;
    info.material = material;
    if (!material) {
        info.isError = true;
        return info;
    }
    info.vertexFormat = material->GetVertexFormat();
    info.isError = material->IsErrorMaterial();
    info.translucent = translucentAtFullAlpha(*material);
    info.noDecal = material->GetMaterialVarFlag(kMaterialVarNoDecal);
    bool found = false;
    IMaterialVar* clientShader = material->FindVar(kClientShaderVar, &found, false);
    info.mouthShader = found && clientShader && clientShader->IsDefined() && clientShader->GetStringValue() && std::strcmp(clientShader->GetStringValue(), kMouthShader) == 0;
    // The loader's tests (stock 0x180063100): the environment map, the power of two frame buffer copy, and the bump flag from a defined
    // `$bumpmap` on a material that needs the tangent space or from a `$phong` that is not zero.
    info.usesEnvCubemap = material->UsesEnvCubemap();
    info.usesFrameBuffer = material->NeedsPowerOfTwoFrameBufferTexture(false);
    found = false;
    IMaterialVar* bump = material->FindVar(kBumpmapVar, &found, false);
    bool bumped = found && bump && bump->IsDefined() && material->NeedsTangentSpace();
    if (!bumped) {
        found = false;
        IMaterialVar* phong = material->FindVar(kPhongVar, &found, false);
        bumped = found && phong && phong->IsDefined() && phong->GetIntValueInternal() != 0;
    }
    info.usesBumpmap = bumped;
    return info;
}

void StockMaterials::reportMissing(const char* path, const char* prefix) {
    system_.FindMaterialEx(path, kModelTextureGroup, kOnAModel, true, prefix);
}

void* StockMaterials::modelMaterialOf(void* decalMaterial) {
    bool found = false;
    IMaterialVar* var = static_cast<IMaterial*>(decalMaterial)->FindVar(kModelMaterialVar, &found, false);
    if (!found || !var || !var->IsDefined() || !var->GetStringValue() || !var->GetStringValue()[0]) return nullptr;
    IMaterial* replacement = system_.FindMaterial(var->GetStringValue(), kDecalTextureGroup, true, nullptr);
    return replacement && !replacement->IsErrorMaterial() ? replacement : nullptr;
}

// ---- textures

class StockTextures::Regenerator final : public g64tex::gmod::ITextureRegenerator {
public:
    explicit Regenerator(TextureFill* fill) : fill_(fill) {}
    void RegenerateTextureBits(g64tex::gmod::ITexture* texture, g64tex::gmod::IVTFTexture* vtf, g64tex::gmod::Rect*) override {
        fill_->fill(vtf->ImageData(), texture->GetActualWidth(), texture->GetActualHeight(), vtf->RowSizeInBytes(0));
    }
    void Release() override {}

private:
    TextureFill* fill_;
};

StockTextures::StockTextures(g64ms::IMaterialSystem& system) : system_(system) {}
StockTextures::~StockTextures() = default;

static g64tex::gmod::ITexture* asTexture(TextureHandle handle) { return static_cast<g64tex::gmod::ITexture*>(handle); }

TextureHandle StockTextures::createRenderTarget(const char* name, int width, int height) {
    system_.BeginRenderTargetAllocation();
    g64ms::ITexture* texture = system_.CreateNamedRenderTargetTextureEx2(name, width, height, RT_SIZE_NO_CHANGE, static_cast<ImageFormat>(kBgra8888),
                                                                         MATERIAL_RT_DEPTH_NONE, kRenderTargetTextureFlags, 0);
    system_.EndRenderTargetAllocation();
    if (texture) asTexture(texture)->IncrementReferenceCount();
    return texture;
}

TextureHandle StockTextures::createProceduralTexture(const char* name, const char* textureGroup, int width, int height, uint32_t flags) {
    return system_.CreateProceduralTexture(name, textureGroup, width, height, static_cast<ImageFormat>(kBgra8888), static_cast<int>(flags));
}

void StockTextures::setRegenerator(TextureHandle texture, TextureFill* fill) {
    // The texture drops its old regenerator (and may call it) before the new one replaces it here.
    std::unique_ptr<Regenerator> next = fill ? std::make_unique<Regenerator>(fill) : nullptr;
    asTexture(texture)->SetTextureRegenerator(next.get());
    regenerators_[texture] = std::move(next);
}

void StockTextures::download(TextureHandle texture) { asTexture(texture)->Download(); }

TextureHandle StockTextures::findTexture(const char* name) {
    g64ms::ITexture* texture = system_.FindTexture(name, nullptr, false);
    return texture && !asTexture(texture)->IsError() ? texture : nullptr;
}

bool StockTextures::drawsGlintTarget() const {
    // Asked for every eye: the object is one for as long as the material system is there.
    int code = 0;
    if (!hardware_) hardware_ = system_.GetHardwareConfig(kHardwareConfigInterface, &code);
    const auto* hardware = static_cast<const IMaterialSystemHardwareConfig*>(hardware_);
    return hardware && hardware->GetDXSupportLevel() >= kGlintTargetDxLevel;
}

int StockTextures::width(TextureHandle texture) { return asTexture(texture)->GetActualWidth(); }
int StockTextures::height(TextureHandle texture) { return asTexture(texture)->GetActualHeight(); }
void StockTextures::retain(TextureHandle texture) { asTexture(texture)->IncrementReferenceCount(); }
void StockTextures::release(TextureHandle texture) { asTexture(texture)->DecrementReferenceCount(); }

// ---- the direct path

void StockDirectPath::flush() { system_.Flush(true); }

void* StockDirectPath::debugMaterial(DebugMaterial which) {
    IMaterial* material = system_.FindMaterial(kDebugMaterialPaths[static_cast<int>(which)], kDebugTextureGroup, false, nullptr);
    return material && !material->IsErrorMaterial() ? material : nullptr;
}

void StockDirectPath::loadDebugMaterials() {
    releaseDebugMaterials();
    for (const char* path : kMaterialsAtStart) {
        IMaterial* material = system_.FindMaterial(path, kDebugTextureGroup, true, nullptr);
        if (!material) continue;
        material->IncrementReferenceCount();
        held_.push_back(material);
    }
}

void StockDirectPath::releaseDebugMaterials() {
    for (IMaterial* material : held_) material->DecrementReferenceCount();
    held_.clear();
}

void StockDirectPath::drawQuads(DebugMaterial which, const DebugQuad* quads, size_t count) {
    auto* material = static_cast<IMaterial*>(debugMaterial(which));
    if (!material) return;
    g64ms::IMatRenderContext* context = system_.GetRenderContext();
    bool found = false;
    IMaterialVar* color = material->FindVar("$color", &found, false);
    for (size_t i = 0; i < count; ++i) {
        if (found && color) color->SetVecValue(quads[i].color, 3);
        context->Bind(material, nullptr);
        ::IMesh* mesh = context->GetDynamicMesh(true, nullptr, nullptr, material);
        MeshDesc_t locked;
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        mesh->LockMesh(kQuadVertices, kQuadIndices, locked);
        for (int v = 0; v < kQuadVertices; ++v) {
            auto* position = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(locked.m_pPosition) + static_cast<size_t>(v) * locked.m_VertexSize_Position);
            std::memcpy(position, &quads[i].corners[v], sizeof(float) * 3);
        }
        for (int index = 0; index < kQuadIndices; ++index) locked.m_pIndices[index] = kQuadCorners[index];
        mesh->UnlockMesh(kQuadVertices, kQuadIndices, locked);
        mesh->Draw();
    }
}

void StockDirectPath::drawRenderMesh(void* mesh, void* material, void* proxyData, const BoneMatrix& meshToWorld) {
    g64ms::IMatRenderContext* context = system_.GetRenderContext();
    ::VMatrix model;
    std::memset(&model, 0, sizeof model);
    model[3][3] = 1.0f;
    std::memcpy(&model, &meshToWorld, sizeof meshToWorld);
    context->MatrixMode(MATERIAL_MODEL);
    context->PushMatrix();
    context->LoadMatrix(model);
    context->Bind(static_cast<IMaterial*>(material), proxyData);
    static_cast<::IMesh*>(mesh)->Draw();
    context->MatrixMode(MATERIAL_MODEL);
    context->PopMatrix();
}

void StockDirectPath::setFlashlight(const ShadowState* flashlight) {
    g64ms::IMatRenderContext& context = *system_.GetRenderContext();
    if (flashlight) ContextStream::setFlashlight(context, *flashlight);
    else context.SetFlashlightMode(false);
}

}   // namespace sr

#include "a2_connect.h"
#include "stock_services.h"

namespace sr {

namespace {

class Connected final : public MaterialSystemServices {
public:
    explicit Connected(g64ms::IMaterialSystem& system) : materialsImpl(system), texturesImpl(system), directImpl(system) {}
    StockMaterials materialsImpl;
    StockTextures texturesImpl;
    StockDirectPath directImpl;
    std::unique_ptr<StockFront> stockFront;
};

}   // namespace

std::unique_ptr<MaterialSystemServices> connectMaterialSystem(void* materialSystem) {
    if (!materialSystem) return nullptr;
    auto& system = *static_cast<g64ms::IMaterialSystem*>(materialSystem);
    auto connected = std::make_unique<Connected>(system);
    connected->materials = &connected->materialsImpl;
    connected->decalMaterials = &connected->materialsImpl;
    connected->textures = &connected->texturesImpl;
    connected->direct = &connected->directImpl;
    if (auto* set = static_cast<StudioServiceSet*>(system.QueryInterface(kStudioServicesName))) {
        connected->front = set->front;
        connected->geometry = set->geometry;
        connected->ownRenderer = true;
        connected->materialsImpl.setLoader(set->front);
    } else {
        connected->stockFront = std::make_unique<StockFront>(system);
        connected->front = connected->stockFront.get();
        connected->geometry = connected->stockFront.get();
    }
    return connected;
}

}   // namespace sr
