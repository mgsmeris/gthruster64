// A fake of the material system's command stream (a2_api.h) for the offline draw tests. Draws are reserved in order on
// the "game thread", filled by any thread, and executed by presentFrame()/executeFrames() in reservation order into a log of
// operations that does not depend on which thread recorded what (bind tokens are resolved to their materials).
#pragma once
#include "a2_api.h"
#include "context_block.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace sr::fake {

enum class OpCode : uint8_t { Bind, Color, ModelMatrix, Palette, BoneMap, BoneWeights, Draw, Morph, Lighting, EyeParams, Shadow, Dynamic, ColorStream, Glint, EndDraw };

struct Op {
    OpCode code{};
    uint64_t a = 0, b = 0;
    uint32_t c = 0, d = 0;
    float f[4] = {};
    bool operator==(const Op& other) const { return code == other.code && a == other.a && b == other.b && c == other.c && d == other.d && std::memcmp(f, other.f, sizeof f) == 0; }
};

inline uint64_t hashBytes(const void* data, size_t size) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ull;
    return hash;
}

class RecordingStream final : public SubStream {
public:
    RecordingStream(std::vector<Op>* ops, std::atomic<bool>* filled) : ops_(ops), filled_(filled) {}
    void markFilled() { filled_->store(true, std::memory_order_release); }
    void setLighting(const Vec4* ambientCube, int lightCount, const LightDesc* lights) override {
        uint64_t hash = hashBytes(ambientCube, sizeof(Vec4) * kAmbientCubeSides);
        hash ^= hashBytes(lights, sizeof(LightDesc) * static_cast<size_t>(lightCount)) * 31;
        push({OpCode::Lighting, hash, 0, static_cast<uint32_t>(lightCount)});
    }
    void setEyeParams(const EyeShaderParams& params) override { push({OpCode::EyeParams, hashBytes(&params, sizeof params)}); }
    // The texture, a hash of what is made for it (the image or the quads), the quad count and which of the two it is: 1 image, 2 quads, 0 neither.
    void setGlint(const EyeGlintDraw& glint) override {
        const uint32_t kind = glint.image ? 1u : (glint.vertices ? 2u : 0u);
        const uint64_t content = glint.image ? hashBytes(glint.image, kGlintImageBytes) : (glint.vertices ? hashBytes(glint.vertices, sizeof(GlintVertex) * kGlintVerticesPerQuad * glint.quadCount) : 0);
        push({OpCode::Glint, reinterpret_cast<uint64_t>(glint.texture), content, glint.quadCount, kind});
    }
    void setColorStream(const ColorStream* stream) override {
        push({OpCode::ColorStream, stream ? reinterpret_cast<uint64_t>(stream->mesh) : 0, stream ? static_cast<uint64_t>(stream->vertexOffsetInBytes) : 0, stream ? static_cast<uint32_t>(stream->vertexCount) : 0});
    }
    void setShadow(const ShadowState* shadow) override {
        push({OpCode::Shadow, shadow ? hashBytes(shadow->worldToTexture, sizeof shadow->worldToTexture) : 0, shadow ? hashBytes(shadow->flashlightState, sizeof shadow->flashlightState) * (shadow->hasFlashlightState ? 1 : 0) : 0});
    }
    void drawDynamic(const DynamicVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount) override {
        push({OpCode::Dynamic, hashBytes(vertices, sizeof(DynamicVertex) * vertexCount), hashBytes(indices, sizeof(uint16_t) * indexCount), vertexCount, indexCount});
    }
    void bind(BindToken token) override { push({OpCode::Bind, token.value}); }
    void setColorModulation(const float rgba[4]) override {
        Op op{OpCode::Color};
        std::memcpy(op.f, rgba, sizeof op.f);
        ops_->push_back(op);
    }
    void setModelMatrix(const BoneMatrix& matrix) override { push({OpCode::ModelMatrix, hashBytes(&matrix, sizeof matrix)}); }
    void setBonePalette(const BoneMatrix* bones, int count) override { push({OpCode::Palette, hashBytes(bones, sizeof(BoneMatrix) * static_cast<size_t>(count)), 0, static_cast<uint32_t>(count)}); }
    void setBoneMap(const uint16_t* slotToBone, int count) override { push({OpCode::BoneMap, hashBytes(slotToBone, sizeof(uint16_t) * static_cast<size_t>(count)), 0, static_cast<uint32_t>(count)}); }
    void setNumBoneWeights(int count) override { push({OpCode::BoneWeights, 0, 0, static_cast<uint32_t>(count)}); }
    void drawGeometry(GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount) override {
        push({OpCode::Draw, geometry, (uint64_t{baseVertex} << 32) | firstIndex, indexCount});
    }
    void morphWeights(GeometryHandle geometry, uint32_t group, const float weights[4], uint32_t record) override {
        Op op{OpCode::Morph, geometry, group, record};
        std::memcpy(op.f, weights, sizeof op.f);
        ops_->push_back(op);
    }

private:
    void push(Op op) { ops_->push_back(op); }
    std::vector<Op>* ops_;
    std::atomic<bool>* filled_;
};

class FakeRenderFront final : public RenderFront {
public:
    // Called by the executor for every geometry a draw uses; false marks a draw of freed geometry.
    std::function<bool(GeometryHandle)> geometryIsLive;
    // Asked for every box the front tests against the occluders, and for the materials of the ones it hides.
    std::function<bool(const float low[3], const float high[3], const float modelToWorld[3][4])> boxIsHidden;
    bool hidesLateNow = false;      // what boxIsHidden says may have changed since the first question
    std::function<bool(void* material)> materialDrawsPastDepth;

    bool staticPropHidden(const float low[3], const float high[3], const float modelToWorld[3][4], BoxOf) override { return boxIsHidden && boxIsHidden(low, high, modelToWorld); }
    bool hidesLate() override { return hidesLateNow; }
    // Materials with proxies: run for the material, and may change what isTranslucent answers for it.
    std::function<void(void* material)> proxies;
    std::function<bool(void* material)> materialIsTranslucent;
    bool hasProxies(void*) override { return proxies != nullptr; }
    bool modulate(void*, const float*, float) override { return proxies != nullptr; }
    void runProxies(void* material, void*) override { if (proxies) proxies(material); }
    bool isTranslucent(void* material) override { return materialIsTranslucent && materialIsTranslucent(material); }
    bool drawsPastDepth(void* material) override { return materialDrawsPastDepth && materialDrawsPastDepth(material); }

    // The light on the material system's context: what the front was last given.
    LightingState contextLight;
    void setAmbientCube(const Vec4* ambientCube) override { std::copy_n(ambientCube, kAmbientCubeSides, contextLight.ambientCube); }
    void setLocalLights(int lightCount, const LightDesc* lights) override {
        contextLight.lightCount = lightCount;
        std::copy_n(lights, lightCount, contextLight.lights);
    }

    OrderedSlot reserveOrdered() override {
        std::lock_guard<std::mutex> lock(mutex_);
        slots_.emplace_back();
        frameSlots_.push_back(slots_.size());
        return slots_.size();
    }
    BindToken prepareBind(void* material, void* proxyData, bool) override {
        std::lock_guard<std::mutex> lock(mutex_);
        tokenMaterials_.push_back(material);
        proxyOrder.push_back(proxyData);
        return BindToken{tokenMaterials_.size()};
    }
    float pixelWidthOfSphere(const float origin[3], float) override {
        const float distance = std::sqrt(origin[0] * origin[0] + origin[1] * origin[1] + origin[2] * origin[2]);
        return 4000.0f / (1.0f + distance);
    }
    SubStream* openSubStream(OrderedSlot slot) override {
        Slot& target = slotAt(slot);
        target.stream = std::make_unique<RecordingStream>(&target.ops, &target.filled);
        return target.stream.get();
    }
    void closeSubStream(SubStream* stream) override { static_cast<RecordingStream*>(stream)->markFilled(); }
    void* allocFrameData(size_t bytes, size_t alignment) override {
        std::lock_guard<std::mutex> lock(mutex_);
        void* memory = ::operator new(bytes, std::align_val_t(alignment));
        arena_.push_back({memory, alignment});
        return memory;
    }
    uint64_t frameDataSerial() const override { return dataSerial; }
    uint64_t dataSerial = 0;                                    // a front that cannot tell, unless a test says otherwise
    uint64_t recordingFrame() const override { return recording_.load(std::memory_order_acquire); }
    uint64_t completedFrame() const override { return completed_.load(std::memory_order_acquire); }

    // Hands the frame to the render side. Game thread.
    void presentFrame() {
        std::lock_guard<std::mutex> lock(mutex_);
        inFlight_.push_back({recording_.load(), std::move(frameSlots_)});
        frameSlots_.clear();
        recording_.fetch_add(1, std::memory_order_release);
    }

    // The render thread's work: executes every presented frame, waiting for unfinished slots.
    void executeFrames() {
        for (;;) {
            Frame frame;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (inFlight_.empty()) return;
                frame = std::move(inFlight_.front());
                inFlight_.pop_front();
            }
            std::vector<Op> log;
            for (const OrderedSlot id : frame.slots) {
                Slot& slot = slotAt(id);
                if (!slot.filled.load(std::memory_order_acquire)) {
                    ++waits;
                    while (!slot.filled.load(std::memory_order_acquire)) std::this_thread::yield();
                }
                for (Op op : slot.ops) {
                    if (op.code == OpCode::Bind) op.a = reinterpret_cast<uint64_t>(tokenMaterial(op.a));
                    if (op.code == OpCode::Draw && geometryIsLive && !geometryIsLive(op.a)) ++drawsOfFreedGeometry;
                    log.push_back(op);
                }
                log.push_back({OpCode::EndDraw});
            }
            frames.push_back(std::move(log));
            completed_.store(frame.number, std::memory_order_release);
        }
    }

    ~FakeRenderFront() override {
        for (const auto& block : arena_) ::operator delete(block.first, std::align_val_t(block.second));
    }

    std::vector<std::vector<Op>> frames;      // executed, one log per frame
    std::vector<void*> proxyOrder;            // proxy data of every bind preparation, in order
    size_t waits = 0, drawsOfFreedGeometry = 0;

private:
    struct Slot {
        std::atomic<bool> filled{false};
        std::vector<Op> ops;
        std::unique_ptr<RecordingStream> stream;
    };
    struct Frame {
        uint64_t number = 0;
        std::vector<OrderedSlot> slots;
    };

    Slot& slotAt(OrderedSlot id) {
        std::lock_guard<std::mutex> lock(mutex_);
        return slots_[static_cast<size_t>(id - 1)];
    }
    void* tokenMaterial(uint64_t token) {
        std::lock_guard<std::mutex> lock(mutex_);
        return tokenMaterials_[static_cast<size_t>(token - 1)];
    }

    std::mutex mutex_;
    std::deque<Slot> slots_;                  // a deque keeps the slots a worker holds in place while new ones are reserved
    std::vector<OrderedSlot> frameSlots_;
    std::deque<Frame> inFlight_;
    std::vector<void*> tokenMaterials_;
    std::vector<std::pair<void*, size_t>> arena_;
    std::atomic<uint64_t> recording_{1};
    std::atomic<uint64_t> completed_{0};
};

// The texture service (a2_api.h) over plain memory: textures are records the test can look at, a download runs the regenerator
// into a BGRA8888 image kept in the record.
class FakeTextureService final : public TextureService {
public:
    struct Texture {
        std::string name, group;
        int width = 0, height = 0;
        uint32_t flags = 0;
        bool renderTarget = false;
        TextureFill* fill = nullptr;
        int references = 1;
        size_t downloads = 0;
        std::vector<uint8_t> bits;
    };

    TextureHandle createRenderTarget(const char* name, int width, int height) override {
        Texture& texture = add(name, "", width, height);
        texture.renderTarget = true;
        return &texture;
    }
    TextureHandle createProceduralTexture(const char* name, const char* textureGroup, int width, int height, uint32_t flags) override {
        Texture& texture = add(name, textureGroup, width, height);
        texture.flags = flags;
        texture.bits.assign(static_cast<size_t>(width) * height * 4, 0);
        return &texture;
    }
    void setRegenerator(TextureHandle handle, TextureFill* fill) override { at(handle).fill = fill; }
    bool drawsGlintTarget() const override { return glintTarget; }
    void download(TextureHandle handle) override {
        Texture& texture = at(handle);
        ++texture.downloads;
        if (texture.fill) texture.fill->fill(texture.bits.data(), texture.width, texture.height, texture.width * 4);
    }
    TextureHandle findTexture(const char* name) override {
        const auto found = textures_.find(name);
        return found == textures_.end() ? nullptr : found->second.get();
    }
    int width(TextureHandle handle) override { return at(handle).width; }
    int height(TextureHandle handle) override { return at(handle).height; }
    void retain(TextureHandle handle) override { ++at(handle).references; }
    void release(TextureHandle handle) override { --at(handle).references; }

    bool glintTarget = false;                 // what drawsGlintTarget() answers

    // A texture that exists before anything is created, as the material system's own `vgui/black`.
    Texture& addExisting(const char* name) { return add(name, "", 1, 1); }
    Texture& at(TextureHandle handle) { return *static_cast<Texture*>(handle); }

private:
    Texture& add(const char* name, const char* group, int width, int height) {
        auto texture = std::make_unique<Texture>();
        texture->name = name;
        texture->group = group;
        texture->width = width;
        texture->height = height;
        Texture& reference = *texture;
        textures_[name] = std::move(texture);
        return reference;
    }
    std::map<std::string, std::unique_ptr<Texture>> textures_;
};

// Decal materials that name a model material: a table from a decal material to the material `$modelmaterial` resolves to.
class FakeDecalMaterials final : public DecalMaterials {
public:
    void* modelMaterialOf(void* decalMaterial) override {
        ++queries;
        const auto found = replacements.find(decalMaterial);
        return found == replacements.end() ? nullptr : found->second;
    }
    std::map<void*, void*> replacements;
    size_t queries = 0;
};

}   // namespace sr::fake
