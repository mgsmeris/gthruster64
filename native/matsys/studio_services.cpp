#include "studio_services.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iterator>
#include <string_view>

#include "mathlib/vector.h"

#include "diag.h"
#include "draw_lightmap.h"
#include "material.h"
#include "material_dict.h"
#include "material_var.h"
#include "queued_mesh.h"
#include "render_context.h"
#include "var_block.h"
#include "vmt.h"
#include "../sr/draw_vars.h"
#include "../sr/eyes.h"

extern "C" void Sa12SetMeshBaseVertex(IMesh* mesh, int baseVertex);
extern "C" void Sa12SetMeshVertexIdBase(IMesh* mesh, int vertexIdBase);
extern "C" void Sa12GroupDraws(bool on);
extern "C" void Sa12FarImpostorBegin(const impostor::Capture* capture);
extern "C" void Sa12FarImpostorEnd(uint32_t meshDraws);

namespace g64ms {

namespace {

constexpr char kGlintMaterialName[] = "___glintbuildmaterial";
constexpr char kGlintMaterialDocument[] = "\"EyeGlint\"\n{\n}\n";
constexpr char kGeometryBudgetGroup[] = "Model textures";
constexpr int kColorVertexBytes = 4;   // D3DCOLOR per vertex
constexpr size_t kFrameDataAlignment = FrameBuffer::kAlignment;

Material* materialOf(void* material) {
    return static_cast<Material*>(static_cast<IMaterialInternal*>(static_cast<IMaterial*>(material)));
}

// The variable of `name` in `vars`, case insensitive, or -1. `last` is where it was the last time: materials of one shader have it in one place.
int findVar(IMaterialVar* const* vars, size_t count, const char* name, int& last) {
    const auto isIt = [&](size_t i) { return _stricmp(vars[i]->GetName(), name) == 0; };
    if (last >= 0 && static_cast<size_t>(last) < count && isIt(static_cast<size_t>(last))) return last;
    for (size_t i = 0; i < count; ++i) {
        if (isIt(i)) return last = static_cast<int>(i);
    }
    return -1;
}

}   // namespace

// A draw: its commands, waiting for the render thread, and what they refer to.
class StudioServices::SlotStream final : public sr::StreamRecording {
public:
    Slot* slot = nullptr;
};

struct StudioServices::Slot {
    Slot() { commands.slot = this; }
    SlotStream commands;
    impostor::Capture picture;             // the draw is to be taken as a picture as well (stamp 0: it is not)
    std::atomic<bool> filled{false};
};

struct StudioServices::Geometry {
    sr::GeometryDesc desc;
    std::vector<uint8_t> blob;
    IMesh* mesh = nullptr;                 // render thread; null when it could not be made
    std::vector<IMorph*> morphs;           // render thread; one per sr::GeometryDesc::morphs entry, null where it could not be made
    std::atomic<bool> resident{false};
};

std::atomic<uint64_t> StudioServices::s_slotWaitNanoseconds{0};

StudioServices::StudioServices() = default;
StudioServices::~StudioServices() = default;

std::unique_ptr<StudioServices::Slot> StudioServices::takeSlot() {
    if (spareSlots_.empty()) return std::make_unique<Slot>();
    std::unique_ptr<Slot> slot = std::move(spareSlots_.back());
    spareSlots_.pop_back();
    slot->filled.store(false, std::memory_order_relaxed);
    return slot;
}

// The spares are capped near what one busy frame uses.
void StudioServices::releaseSlots(void* object) {
    constexpr size_t kMaxSpareSlots = 8192;
    std::unique_ptr<SlotList> list(static_cast<SlotList*>(object));
    StudioServices& owner = *list->owner;
    const size_t kept = (std::min)(list->slots.size(), kMaxSpareSlots - owner.spareSlots_.size());
    std::move(list->slots.begin(), list->slots.begin() + static_cast<ptrdiff_t>(kept), std::back_inserter(owner.spareSlots_));
    list->slots.clear();
    owner.spareLists_.push_back(std::move(list));
}

StudioServices::BindRecord* StudioServices::recordBind(Material& material, VarBlock& block, bool ownTint) {
    FrameBuffer& buffer = queue_->recording();
    const uint64_t serial = queue_->bufferSerial();
    buffer.holdForFrame();   // the draw may end up in a later buffer
    if (material.lastQueuedFrame() != serial) {
        material.keepForFrame();
        buffer.retain(&material, [](void* kept) { static_cast<Material*>(kept)->dropFromFrame(); });
        material.setLastQueuedFrame(serial);
    }
    if (block.lastBuffer != serial) {
        block.addRef();
        buffer.retain(&block, [](void* kept) { static_cast<VarBlock*>(kept)->release(); });
        block.lastBuffer = serial;
    }
    return new (buffer.allocateData(sizeof(BindRecord))) BindRecord{&material, &block, ownTint};
}

void StudioServices::setPendingFlush(void (*flush)(void* context), void* context) {
    pendingFlush_ = flush;
    pendingFlushContext_ = context;
}

void StudioServices::attach(RenderQueue& queue, QueuedRenderContext& context, RenderContext&, MaterialDict& materials) {
    queue_ = &queue;
    queue.setBeforeWait([](void* self) {
        auto& services = *static_cast<StudioServices*>(self);
        if (services.pendingFlush_) services.pendingFlush_(services.pendingFlushContext_);
    }, this);
    context_ = &context;
    occluded_.attach(queue, context);
    const auto create = [&](const std::string& name, const std::string& text) {
        auto document = std::make_unique<VmtDoc>();
        document->parseOwned(std::vector<char>(text.begin(), text.end()));
        return materials.create(name, std::move(document));
    };
    glintMaterial_ = create(kGlintMaterialName, kGlintMaterialDocument);
    if (glintMaterial_) {
        glintMaterial_->IncrementReferenceCount();
        glintMaterial_->ensureProxies();
    }
    depth_.make([&](const sr::DepthMaterials::Kind& kind) -> IMaterial* {
        std::string text = std::string("\"") + sr::DepthMaterials::kShader + "\"\n{\n";
        kind.keys([&](const char* key, int value) { text += std::string("\"") + key + "\" \"" + std::to_string(value) + "\"\n"; });
        return create(kind.name(), text + "}\n");
    });
}

void StudioServices::detach() {
    propBinds_.clear();
    openList_ = nullptr;
    openListBuffer_ = ~0ull;
    depth_.release();
    if (glintMaterial_) glintMaterial_->DecrementReferenceCount();
    glintMaterial_ = nullptr;
    if (queue_) queue_->setBeforeWait(nullptr, nullptr);
    if (context_) occluded_.detach(*context_);
    queue_ = nullptr;
    context_ = nullptr;
}

// ---- RenderFront

sr::OrderedSlot StudioServices::reserveOrdered() {
    std::unique_ptr<Slot> taken = takeSlot();
    Slot* const slot = taken.get();
    const FarImpostors::Materials materials = impostors_.propOpen() ? pendingMaterials() : FarImpostors::Materials::Plain;
    bindMissing_ = false;
    propBinds_.clear();
    FrameBuffer& buffer = queue_->recording();
    occluded_.markCapture(buffer, *context_, queue_->frameNumber());
    slot->picture = impostors_.slotCapture(buffer, materials);
    auto* command = buffer.append<SlotCommand>(&runSlot, CommandKind::Slot);
    command->services = this;
    command->slot = slot;
    if (openListBuffer_ != queue_->bufferSerial()) {
        if (spareLists_.empty()) spareLists_.push_back(std::make_unique<SlotList>(SlotList{this, {}}));
        openList_ = spareLists_.back().release();
        spareLists_.pop_back();
        openListBuffer_ = queue_->bufferSerial();
        buffer.retain(openList_, &releaseSlots);
    }
    openList_->slots.push_back(std::move(taken));
    // The next draw's: a worker and the render thread wrote to it last.
    if (!spareSlots_.empty()) _mm_prefetch(reinterpret_cast<const char*>(&spareSlots_.back()->filled), _MM_HINT_T0);
    return reinterpret_cast<sr::OrderedSlot>(slot);
}

sr::BindToken StudioServices::prepareBind(void* material, void* proxyData, bool tinted) {
    Material& asked = *materialOf(material);
    if (void* record = asked.heldBind(queue_->bufferSerial(), tinted)) {
        if (impostors_.propOpen()) propBinds_.push_back(static_cast<const BindRecord*>(record));
        return {reinterpret_cast<uint64_t>(record)};
    }
    QueuedRenderContext::PreparedBind prepared;
    bool ownTint = false;
    if (!heldBind(asked, tinted, &prepared)) {
        const VarBlock* const before = asked.publishedVars();
        ownTint = asked.HasProxy();
        if (!context_->prepareBind(asked, proxyData, &prepared, tinted && !ownTint, false)) {
            bindMissing_ = true;
            return {};
        }
        if (inPropPass_ && !ownTint) asked.passBind = {propPass_, prepared.material};
        // Only a new block has the colours as they are now.
        if (prepared.material == &asked && prepared.block != before && !ownTint) holdShadow(asked, *prepared.block);
    }
    // A sub-rectangle's bind is prepared with its page: the page is what the record keeps and draws.
    Material& target = *prepared.material;
    BindRecord* record = recordBind(target, *prepared.block, ownTint);
    if (prepared.block == target.publishedVars()) target.holdBind({record, queue_->bufferSerial()});
    if (impostors_.propOpen()) propBinds_.push_back(record);
    return {reinterpret_cast<uint64_t>(record)};
}

bool StudioServices::readsModelMatrix(void* material) { return materialOf(material)->readsModelMatrix(); }

bool StudioServices::hasProxies(void* material) { return materialOf(material)->HasProxy(); }
bool StudioServices::countsProxies(void* material) { return materialOf(material)->countsProxies(); }
sr::RenderFront::ProxyUse StudioServices::proxyUse(void* material) {
    switch (materialOf(material)->proxyUse()) {
        case Material::ProxyUse::None: return ProxyUse::None;
        case Material::ProxyUse::Repeatable: return ProxyUse::Repeatable;
        default: return ProxyUse::Counted;
    }
}
const std::atomic<uint32_t>* StudioServices::proxyChanges() { return &Material::proxyChanges(); }
void StudioServices::runProxies(void* material, void* proxyData) { materialOf(material)->CallBindProxy(proxyData); }
bool StudioServices::isTranslucent(void* material) { return materialOf(material)->translucentNow(); }

void StudioServices::loadAhead(void* material) { materialOf(material)->loadAhead(); }

bool StudioServices::materialLoading(void* handle, bool start) {
    const auto loading = [start](Material& material) {
        if (start) material.requestLoad(G64_LOAD);
        return material.loadPending();
    };
    Material* material = materialOf(handle);
    if (loading(*material)) return true;
    // A part of a page is drawn with the page. Which one is known now that its own load is over, so this does not wait.
    Material* page = material->subRectPage();
    return page && loading(*page);
}

bool StudioServices::holdsDrawState(void* handle, const float* color, float alpha) {
    Material* material = materialOf(handle);
    if (Material* page = material->subRectPage()) material = page;
    if (!material->holdsModulation(color, alpha)) return false;
    if (material->holdsLightmap(nullptr)) return true;
    const MaterialVar* lightmap = material->lightmapVar();
    return !lightmap || !lightmap->IsDefined();
}

void StudioServices::setLightmap(void* handle, void* texture) {
    writeLightmap(*materialOf(handle), static_cast<ITexture*>(texture), [&](const char* name) { return context_->textures().find(name, sr::kLightmapGroup, 0); });
}

void StudioServices::expectDraw(void* material) {
    if (material) materialOf(material)->expectDraw();
}

// One look at a material that has it all, as nearly every mesh of a pass over static props finds it.
sr::RenderFront::Ready StudioServices::ready(void* handle, const float* color, float alpha, void* lightmap) {
    bool translucent = false;
    if (materialOf(handle)->holdsDraw(color, alpha, lightmap, &translucent)) return translucent ? Ready::Translucent : Ready::Opaque;
    return RenderFront::ready(handle, color, alpha, lightmap);
}

void* StudioServices::depthMaterial(void* behind, int type) {
    Material& mesh = *materialOf(behind);
    if ((mesh.translucentNow() && !mesh.IsAlphaTested()) || mesh.GetMaterialVarFlag(MATERIAL_VAR_NO_DRAW)) return nullptr;
    return depth_.standFor(mesh, static_cast<sr::OverrideType>(type), [](IMaterial& chosen) {
        auto& depth = static_cast<Material&>(chosen);
        if (!depth.loadPending()) return;
        depth.requestLoad(G64_LOAD);   // the first use, or the shaders were just reset: a shadow is not left out for a frame
        depth.awaitLoad();
    });
}

void StudioServices::leaveBound(void* material) { context_->boundByModel(*materialOf(material)); }

void StudioServices::setShadowedMaterial(void* shadow, void* behind) {
    Material& material = *materialOf(shadow);
    MaterialVar* var = material.shadowedMaterialVar();
    if (!var) return;
    Material* shown = behind ? materialOf(behind) : nullptr;
    if (shown && !shown->translucentNow() && !shown->IsAlphaTested()) shown = nullptr;   // sr::cutsShadow
    const uint32_t change = shown ? shown->GetChangeID() : 0;
    const bool again = material.serial() == shadowed_.shadow && shown == shadowed_.shown && change == shadowed_.shownChange;
    if (!leftShadowed(material)) ++shadowed_.shadowValues;
    // The copy of the shadow material's variables holds copies of the other's, so a change of those is one of its own.
    if (var->type() != MATERIAL_VAR_TYPE_MATERIAL || var->storedMaterial() != shown) var->SetMaterialValue(shown);
    else if (shown && !again) material.ReportVarChanged(var);
    shadowed_ = {material.serial(), shown, change, material.GetChangeID(), material.renderStateSerial(), shadowed_.shadowValues};
}

bool StudioServices::heldBind(Material& asked, bool tinted, QueuedRenderContext::PreparedBind* prepared) const {
    if (showsShadowed(asked)) {
        prepared->material = &asked;
        prepared->block = heldShadow(asked);
        return prepared->block != nullptr;
    }
    // The block is compared as well: another material's proxy may be Lua, which can change this one within the pass.
    Material* known = inPropPass_ && asked.passBind.pass == propPass_ ? asked.passBind.drawn : nullptr;
    if (!known || !known->publishedVars() || known->publishedChangeId() != known->GetChangeID() || (!tinted && known->tintUnpublished())) return false;
    prepared->material = known;
    prepared->block = known->publishedVars();
    return true;
}

bool StudioServices::leftShadowed(const Material& asked) const {
    return asked.serial() == shadowed_.shadow && asked.GetChangeID() == shadowed_.shadowChange && asked.renderStateSerial() == shadowed_.shadowState;
}

VarBlock* StudioServices::heldShadow(const Material& shadow) const {
    const Material& shown = *shadowed_.shown;
    const Material::ShadowBlock& held = shown.shadowBlock();
    if (!held.block || held.shadowValues != shadowed_.shadowValues || held.changeId != shown.GetChangeID()) return nullptr;
    float shadowTint[4], tint[4];
    shadow.readTint(shadowTint);
    shown.readTint(tint);
    return std::equal(shadowTint, std::end(shadowTint), held.shadowTint) && std::equal(tint, std::end(tint), held.tint) ? held.block : nullptr;
}

void StudioServices::holdShadow(const Material& shadow, VarBlock& block) {
    if (!showsShadowed(shadow)) return;   // the bind loaded it
    Material& shown = *shadowed_.shown;
    if (shown.InMaterialPage()) return;   // the block shows the page, which has the values
    Material::ShadowBlock held{&block, shadowed_.shadowValues, shown.GetChangeID()};
    shadow.readTint(held.shadowTint);
    shown.readTint(held.tint);
    block.addRef();
    shown.keepShadowBlock(held);
}

void StudioServices::writeEyeVars(void* material, const sr::EyeVars& vars) {
    sr::storeEyeVars(vars, [&](sr::EyeVar which) { return materialOf(material)->eyeVar(static_cast<size_t>(which)); });
}
void StudioServices::writeEyeGlint(void* material, sr::TextureHandle glint) {
    if (MaterialVar* var = materialOf(material)->eyeVar(static_cast<size_t>(sr::EyeVar::Glint))) var->SetTextureValue(static_cast<ITexture*>(glint));
}
bool StudioServices::takesGlint(void* material) { return materialOf(material)->eyeVar(static_cast<size_t>(sr::EyeVar::Glint)) != nullptr; }

// Lua may read the values right after the draw, so a material that is still loading (one the shaders were just reset for) is waited for.
bool StudioServices::modulate(void* handle, const float* color, float alpha) {
    Material& asked = *materialOf(handle);
    if (asked.loadPending() || !asked.holdsModulation(color, alpha)) {
        asked.requestLoad(G64_LOAD);
        asked.awaitLoad();
        // A sub-rectangle's page holds the values.
        if (Material* ready = context_->readyMaterial(asked)) ready->modulateUnreported(color, alpha);
    }
    return asked.HasProxy();
}

void StudioServices::beginPropPass() {
    ++propPass_;
    inPropPass_ = true;
}

void StudioServices::endPropPass() { inPropPass_ = false; }

float StudioServices::pixelWidthOfSphere(const float origin[3], float radius) {
    return context_->ComputePixelWidthOfSphere(Vector(origin[0], origin[1], origin[2]), radius);
}

void StudioServices::setAmbientCube(const sr::Vec4* ambientCube) {
    if (context_) sr::ContextStream::setAmbientCube(*context_, ambientCube);
}
void StudioServices::setLocalLights(int lightCount, const sr::LightDesc* lights) {
    if (context_) sr::ContextStream::setLocalLights(*context_, lightCount, lights);
}

bool StudioServices::staticPropHidden(const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4], BoxOf of) {
    const bool hidden = occluded_.hidden(*context_, queue_->frameNumber(), boxMin, boxMax, modelToWorld, of != BoxOf::PropDetails);
    if (of == BoxOf::Entity) occluded_.software().countEntity(hidden);
    return hidden;
}

bool StudioServices::drawsPastDepth(void* handle) {
    Material& material = *materialOf(handle);
    if (material.GetMaterialVarFlag(MATERIAL_VAR_IGNOREZ | MATERIAL_VAR_ZNEARER)) return true;
    const IMaterialVar* sway = material.treeSwayVar();
    return sway && sway->GetIntValueInternal() != 0;
}

bool StudioServices::drawPropPicture(const sr::PropPicture& prop) {
    bindMissing_ = false;
    propBinds_.clear();
    return impostors_.drawProp(*queue_, *context_, prop);
}

void StudioServices::endPropPicture() { impostors_.endProp(); }

// What the binds prepared for the next slot allow: a picture stands for an opaque or alpha-tested material that looks the same every frame.
FarImpostors::Materials StudioServices::pendingMaterials() const {
    for (const BindRecord* record : propBinds_) {
        Material& material = *record->material;
        if (material.IsTranslucent() || material.HasProxy() || material.NeedsPowerOfTwoFrameBufferTexture(false) || material.NeedsFullFrameBufferTexture(false))
            return FarImpostors::Materials::Unsuited;
    }
    return bindMissing_ || propBinds_.empty() ? FarImpostors::Materials::NotReady : FarImpostors::Materials::Plain;
}

void* StudioServices::allocFrameData(size_t bytes, size_t alignment) {
    if (alignment > kFrameDataAlignment) return nullptr;
    FrameBuffer& buffer = queue_->recording();
    buffer.holdForFrame();
    return buffer.allocateData(bytes);
}

sr::SubStream* StudioServices::openSubStream(sr::OrderedSlot slot) {
    constexpr size_t kMaxRecordingKept = 4096;   // a static prop's recording takes a few hundred bytes
    sr::StreamRecording& commands = reinterpret_cast<Slot*>(slot)->commands;
    commands.reset(kMaxRecordingKept);           // of the last draw that had the slot
    return &commands;
}

void StudioServices::closeSubStream(sr::SubStream* stream) {
    Slot& slot = *static_cast<SlotStream*>(stream)->slot;
    slot.filled.store(true, std::memory_order_release);
    slot.filled.notify_all();
}

// ---- the render thread

SlotWeight StudioServices::slotWeight(const void* payload, bool wait) {
    const Slot& slot = *static_cast<const SlotCommand*>(payload)->slot;
    SlotWeight info;
    if (!slot.filled.load(std::memory_order_acquire)) {
        if (!wait) return info;
        const auto start = std::chrono::steady_clock::now();
        slot.filled.wait(false, std::memory_order_acquire);
        s_slotWaitNanoseconds.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
                                        std::memory_order_relaxed);
    }
    info.filled = true;
    info.parallel = !slot.commands.drawsOwnTargets();
    info.draws = slot.commands.draws();
    return info;
}

void StudioServices::runSlot(void* executor, const void* payload) {
    const auto* command = static_cast<const SlotCommand*>(payload);
    Slot& slot = *command->slot;
    if (!slot.filled.load(std::memory_order_acquire) && inDrawRun()) {
        drawRunHazard("a model draw not recorded yet");
        return;
    }
    if (!slot.filled.load(std::memory_order_acquire)) {
        const auto start = std::chrono::steady_clock::now();
        slot.filled.wait(false, std::memory_order_acquire);
        s_slotWaitNanoseconds.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
                                        std::memory_order_relaxed);
    }
    RenderContext& context = *static_cast<RenderContext*>(executor);
    StudioServices& services = *command->services;
    services.scratch_[static_cast<size_t>(drawSlot())].accumulatedCount = 0;   // of an earlier slot: its geometry may be gone
    if (slot.picture.stamp != 0) Sa12FarImpostorBegin(&slot.picture);
    {
        sr::ContextStream stream(context, services);
        slot.commands.replay(stream);
    }
    if (slot.picture.stamp != 0) Sa12FarImpostorEnd(slot.commands.draws());
    services.scratch_[static_cast<size_t>(drawSlot())].boundRecord = nullptr;
}

void StudioServices::bind(IMatRenderContext& context, sr::BindToken token, const sr::DrawConstants& constants) {
    auto& renderContext = static_cast<RenderContext&>(context);
    auto* record = reinterpret_cast<BindRecord*>(token.value);
    BindScratch& scratch = scratch_[static_cast<size_t>(drawSlot())];
    std::vector<std::unique_ptr<MaterialVar>>& overrideVars = scratch.overrideVars;
    std::vector<IMaterialVar*>& overrideParams = scratch.overrideParams;
    scratch.boundRecord = record;
    IMaterialVar** params = record->block->params();
    const size_t count = record->block->size();
    const bool modulated = constants.modulated() && !record->ownTint;
    if (!modulated && !constants.hasEye && !constants.glint) {
        renderContext.bindRecorded(*record->material, record->block->drawValues());
        return;
    }

    overrideVars.clear();
    overrideParams.assign(params, params + count);
    enum Overridden { kColor, kAlpha, kEyeOrigin, kIrisU, kIrisV, kGlint };
    const auto overrideVar = [&](Overridden which) -> MaterialVar* {
        static constexpr const char* kNames[] = {"$color", "$alpha", "$eyeorigin", "$irisu", "$irisv", "$glint"};
        static_assert(std::size(kNames) == std::tuple_size_v<decltype(scratch.overridePlaces)>);
        const int index = findVar(params, count, kNames[which], scratch.overridePlaces[which]);
        if (index < 0) return nullptr;
        auto copy = std::make_unique<MaterialVar>(params[index]->GetName(), params[index]->GetNameAsSymbol(), nullptr);
        copy->CopyFrom(params[index]);
        overrideParams[static_cast<size_t>(index)] = copy.get();
        overrideVars.push_back(std::move(copy));
        return overrideVars.back().get();
    };
    if (modulated) {
        if (MaterialVar* color = overrideVar(kColor)) color->SetVecValue3(constants.color[0], constants.color[1], constants.color[2]);
        if (MaterialVar* alpha = overrideVar(kAlpha)) alpha->SetFloatValue(constants.color[3]);
    }
    if (constants.hasEye) {
        if (MaterialVar* origin = overrideVar(kEyeOrigin)) origin->SetVecValue3(constants.eye.origin[0], constants.eye.origin[1], constants.eye.origin[2]);
        if (MaterialVar* irisU = overrideVar(kIrisU)) irisU->SetVecValue4(constants.eye.irisU[0], constants.eye.irisU[1], constants.eye.irisU[2], constants.eye.irisU[3]);
        if (MaterialVar* irisV = overrideVar(kIrisV)) irisV->SetVecValue4(constants.eye.irisV[0], constants.eye.irisV[1], constants.eye.irisV[2], constants.eye.irisV[3]);
    }
    if (constants.glint) {
        if (MaterialVar* glint = overrideVar(kGlint)) glint->SetTextureValue(static_cast<ITexture*>(constants.glint));
    }
    DrawValues values = record->block->drawValues();
    values.params = overrideParams.data();
    renderContext.bindRecorded(*record->material, values);
}

void StudioServices::unbind(IMatRenderContext&) {
    // The copies a bind overrode go out of use; the material reads the shared snapshot again.
    BindScratch& scratch = scratch_[static_cast<size_t>(drawSlot())];
    if (scratch.boundRecord) scratch.boundRecord->material->setDrawValues(scratch.boundRecord->block->drawValues());
    scratch.boundRecord = nullptr;
    scratch.overrideVars.clear();
}

bool StudioServices::bindFlexes(RenderContext& context, sr::GeometryHandle handle, uint32_t baseVertex, const sr::FlexDraw& flex) {
    const Geometry& geometry = *reinterpret_cast<Geometry*>(handle);
    const std::vector<sr::RangeMorph>& ranges = geometry.desc.morphs;
    size_t range = 0;
    while (range < ranges.size() && ranges[range].baseVertex != baseVertex) ++range;
    if (range >= geometry.morphs.size() || !geometry.morphs[range]) return false;
    const size_t current = flex.find(handle, ranges[range].group);
    if (current == flex.groups.size()) return false;

    IMorph* const morph = geometry.morphs[range];
    BindScratch& scratch = scratch_[static_cast<size_t>(drawSlot())];
    const std::span<const sr::FlexWeight> weights = flex.weightsOf(flex.groups[current]);
    for (const BindScratch::Accumulated& held : std::span(scratch.accumulated).first(scratch.accumulatedCount)) {
        if (held.morph != morph || held.weights.size() != weights.size() || std::memcmp(held.weights.data(), weights.data(), weights.size_bytes()) != 0) continue;
        if (held.moves) context.BindMorph(morph);
        return held.moves;
    }

    scratch.accumulatedCount = 0;
    const auto accumulate = [&](IMorph* added, const sr::RangeMorph& data, std::span<const sr::FlexWeight> values) {
        sr::accumulateRangeMorph(context, added, data, values);
        if (scratch.accumulated.size() == scratch.accumulatedCount) scratch.accumulated.emplace_back();
        BindScratch::Accumulated& entry = scratch.accumulated[scratch.accumulatedCount++];
        entry.morph = added;
        entry.moves = context.accumulatesMorph(*added);
        entry.weights.assign(values.begin(), values.end());
        return entry.moves;
    };
    context.BeginMorphAccumulation();
    const bool moves = accumulate(morph, ranges[range], weights);
    // The ranges still to come, as many as the accumulator has room for.
    bool room = true;
    for (size_t g = current; g < flex.groups.size() && room; ++g) {
        const sr::FlexGroup& group = flex.groups[g];
        const Geometry& its = *reinterpret_cast<const Geometry*>(group.geometry);
        for (size_t i = 0; i < its.morphs.size() && room; ++i) {
            IMorph* const next = its.morphs[i];
            if (its.desc.morphs[i].group != group.group || !next || next == morph) continue;
            room = context.hasMorphRoom(*next);
            if (room) accumulate(next, its.desc.morphs[i], flex.weightsOf(group));
        }
    }
    context.EndMorphAccumulation();
    if (moves) context.BindMorph(morph);
    return moves;
}

void StudioServices::drawGeometry(IMatRenderContext& context, sr::GeometryHandle handle, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                                  const sr::ColorStream* colors, const sr::FlexDraw* flex) {
    auto* geometry = reinterpret_cast<Geometry*>(handle);
    if (!geometry->mesh) return;
    Sa12SetMeshBaseVertex(geometry->mesh, static_cast<int>(baseVertex));
    // A flexed range: the draw reads the vertices of its morph from the range's first vertex on.
    const bool morphBound = flex && bindFlexes(static_cast<RenderContext&>(context), handle, baseVertex, *flex);
    if (morphBound) Sa12SetMeshVertexIdBase(geometry->mesh, static_cast<int>(baseVertex));
    // The colour stream of a prop starts at the group's first vertex; the base vertex moves every stream, so the start is taken back by it.
    IMesh* colorMesh = colors && colors->mesh ? static_cast<QueuedMesh*>(colors->mesh)->backing() : nullptr;
    if (colorMesh) geometry->mesh->SetColorMesh(colorMesh, colors->vertexOffsetInBytes - static_cast<int>(baseVertex) * kColorVertexBytes);
    geometry->mesh->Draw(static_cast<int>(firstIndex), static_cast<int>(indexCount));
    if (colorMesh) geometry->mesh->SetColorMesh(nullptr, 0);
    if (morphBound) {
        sr::unbindRangeMorph(context);
        Sa12SetMeshVertexIdBase(geometry->mesh, 0);
    }
}

// The shader API holds a static prop's draws back while the next props' may join them as one instanced draw (shaderapi_instanced_props).
void StudioServices::groupDraws(bool on) { Sa12GroupDraws(on); }

void StudioServices::uploadGlintImage(sr::TextureHandle, const uint8_t*) {
    // The texture library makes procedural textures on the game thread; only the render target glint runs on the render thread.
    if (glintImageReported_) return;
    glintImageReported_ = true;
    Warn("studio services: the procedural eye glint (r_glint_procedural 1) is not drawn over the render thread; the eye keeps its last glint\n");
}

// ---- GeometryService

// The studio renderer outlives the renderer at exit: the game unloads its DLL, without Disconnect, after the material system has shut
// down, and the models it still holds are released from its static destructors. With no queue there is no device either. A geometry
// made then never becomes resident, and one released then is only its record: its mesh and morphs went with the device.
sr::GeometryHandle StudioServices::createGeometry(const sr::GeometryDesc& desc, std::vector<uint8_t>&& blob) {
    auto* geometry = new Geometry;
    geometry->desc = desc;
    if (!queue_) return reinterpret_cast<sr::GeometryHandle>(geometry);
    geometry->blob = std::move(blob);
    queue_->post(&createGeometryOnRenderThread, geometry);
    return reinterpret_cast<sr::GeometryHandle>(geometry);
}

bool StudioServices::isResident(sr::GeometryHandle handle) const {
    const auto* geometry = reinterpret_cast<const Geometry*>(handle);
    // Without a render thread, what the workers posted waits for this one, which may be waiting for the geometry.
    if (queue_ && !geometry->resident.load(std::memory_order_acquire)) queue_->runPosted();
    return geometry->resident.load(std::memory_order_acquire);
}

void StudioServices::releaseGeometry(sr::GeometryHandle handle) {
    auto* geometry = reinterpret_cast<Geometry*>(handle);
    if (!queue_) {
        delete geometry;
        return;
    }
    queue_->post(&destroyGeometryOnRenderThread, geometry);
}

void StudioServices::createGeometryOnRenderThread(void* executor, void* argument) {
    auto* geometry = static_cast<Geometry*>(argument);
    RenderContext& context = *static_cast<RenderContext*>(executor);
    const sr::GeometryDesc& desc = geometry->desc;
    // The packed blob has the vertex size its format gives; without the exact-format flag the shader API rounds a vertex over 16 bytes up to 16.
    const VertexFormat_t format = static_cast<VertexFormat_t>(desc.layout.format) | VERTEX_FORMAT_USE_EXACT_FORMAT;
    IMesh* mesh = context.createStaticMeshRecorded(format, kGeometryBudgetGroup);
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t locked;
    mesh->LockMesh(static_cast<int>(desc.vertexCount), static_cast<int>(desc.indexCount), locked);
    const size_t vertexBytes = static_cast<size_t>(desc.vertexCount) * desc.layout.stride;
    if (static_cast<uint32_t>(locked.m_ActualVertexSize) == desc.layout.stride && locked.m_pPosition && locked.m_pIndices) {
        std::memcpy(locked.m_pPosition, geometry->blob.data(), vertexBytes);
        std::memcpy(locked.m_pIndices, geometry->blob.data() + desc.indexOffset, static_cast<size_t>(desc.indexCount) * sizeof(uint16_t));
        mesh->UnlockMesh(static_cast<int>(desc.vertexCount), static_cast<int>(desc.indexCount), locked);
        geometry->mesh = mesh;
    } else {
        Warn("studio services: a geometry of format %llx has %u bytes per vertex but the shader API lays it out in %d; it is not drawn\n",
             static_cast<unsigned long long>(desc.layout.format), desc.layout.stride, locked.m_ActualVertexSize);
        mesh->UnlockMesh(0, 0, locked);
        context.destroyStaticMeshRecorded(mesh);
    }
    geometry->blob = {};
    geometry->resident.store(true, std::memory_order_release);
    // The load of the model does not wait for its morphs: they are used, and released, on this thread, after this.
    if (!geometry->mesh) return;
    for (const sr::RangeMorph& range : desc.morphs) {
        IMorph* morph = sr::createRangeMorph(context, range);
        geometry->morphs.push_back(morph);
        if (morph && desc.nearest) context.prepareMorph(*morph);
    }
}

void StudioServices::destroyGeometryOnRenderThread(void* executor, void* argument) {
    auto* geometry = static_cast<Geometry*>(argument);
    auto& context = *static_cast<RenderContext*>(executor);
    for (IMorph* morph : geometry->morphs) {
        if (morph) context.DestroyMorph(morph);
    }
    if (geometry->mesh) context.destroyStaticMeshRecorded(geometry->mesh);
    delete geometry;
}

}   // namespace g64ms
