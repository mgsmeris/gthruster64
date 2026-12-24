// A SubStream that keeps what it is told as bytes and tells it again to another SubStream later (docs/studiorender-rewrite.md 4.1).
//
// The renderer's ordered slot is filled on a worker thread while the draw runs on the render thread, so the commands of one draw have
// to wait in a buffer of their own. Everything a command points to is copied, except what the contract of a2_api.h keeps alive until
// the frame has been executed: the glint's image and quads, the vertices and indices of a dynamic draw, and the front objects the
// handles stand for (textures, colour meshes, depth textures).
#pragma once
#include "a2_api.h"

#include <cstring>
#include <type_traits>
#include <vector>

namespace sr {

class StreamRecording : public SubStream {
public:
    void setLighting(const Vec4* ambientCube, int lightCount, const LightDesc* lights) override {
        begin(Op::Lighting);
        put(lightCount);
        putBytes(ambientCube, sizeof(Vec4) * kAmbientCubeSides);
        putBytes(lights, sizeof(LightDesc) * static_cast<size_t>(lightCount));
    }
    void setEyeParams(const EyeShaderParams& params) override { begin(Op::EyeParams); put(params); }
    void setGlint(const EyeGlintDraw& glint) override {
        begin(Op::Glint);
        put(glint);
        drawsOwnTargets_ = true;
    }
    void setColorStream(const ColorStream* stream) override {
        begin(Op::ColorStream);
        put(stream != nullptr);
        if (stream) put(*stream);
    }
    void setGroupable(bool on) override {
        begin(Op::Groupable);
        put(on);
    }
    void setShadow(const ShadowState* shadow) override {
        begin(Op::Shadow);
        put(shadow != nullptr);
        if (shadow) put(*shadow);
    }
    void drawDynamic(const DynamicVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount) override {
        begin(Op::DrawDynamic);
        ++draws_;
        put(vertices);
        put(vertexCount);
        put(indices);
        put(indexCount);
    }
    void bind(BindToken token) override { begin(Op::Bind); put(token); }
    void setColorModulation(const float rgba[4]) override { begin(Op::ColorModulation); putBytes(rgba, sizeof(float) * 4); }
    void setModelMatrix(const BoneMatrix& matrix) override { begin(Op::ModelMatrix); put(matrix); }
    void setBonePalette(const BoneMatrix* bones, int count) override {
        begin(Op::BonePalette);
        put(count);
        putBytes(bones, sizeof(BoneMatrix) * static_cast<size_t>(count));
    }
    void setBoneMap(const uint16_t* slotToBone, int count) override {
        begin(Op::BoneMap);
        put(count);
        putBytes(slotToBone, sizeof(uint16_t) * static_cast<size_t>(count));
    }
    void setNumBoneWeights(int count) override { begin(Op::NumBoneWeights); put(count); }
    void drawGeometry(GeometryHandle geometry, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount) override {
        begin(Op::DrawGeometry);
        ++draws_;
        put(geometry);
        put(baseVertex);
        put(firstIndex);
        put(indexCount);
    }
    void morphWeights(GeometryHandle geometry, uint32_t group, const float weights[4], uint32_t record) override {
        begin(Op::MorphWeights);
        drawsOwnTargets_ = true;
        put(geometry);
        put(group);
        putBytes(weights, sizeof(float) * 4);
        put(record);
    }

    // Tells every recorded command, in order, to `target`.
    inline void replay(SubStream& target) const;
    bool empty() const { return bytes_.empty(); }
    // Empties the recording for the next draw and keeps its memory, unless one large draw grew it past `keep` bytes.
    void reset(size_t keep) {
        if (bytes_.capacity() > keep) std::vector<uint8_t>().swap(bytes_);
        bytes_.clear();
        draws_ = 0;
        drawsOwnTargets_ = false;
    }
    size_t sizeInBytes() const { return bytes_.size(); }

    const std::vector<uint8_t>& bytes() const { return bytes_; }
    // For the material system's parallel draw runs: the draws recorded, and whether any command renders into a target of its own
    // (the eye glint, the flex morphs), which only the render thread may.
    uint32_t draws() const { return draws_; }
    bool drawsOwnTargets() const { return drawsOwnTargets_; }

    enum class Op : uint8_t {
        Lighting, EyeParams, Glint, ColorStream, Shadow, DrawDynamic, Bind, ColorModulation, ModelMatrix, BonePalette, BoneMap,
        NumBoneWeights, DrawGeometry, MorphWeights, Groupable,
    };

private:
    void begin(Op op) { bytes_.push_back(static_cast<uint8_t>(op)); }
    template <class T>
    void put(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        putBytes(&value, sizeof(T));
    }
    void putBytes(const void* source, size_t size) {
        if (!size) return;
        const size_t at = bytes_.size();
        bytes_.resize(at + size);
        std::memcpy(bytes_.data() + at, source, size);
    }

    std::vector<uint8_t> bytes_;
    uint32_t draws_ = 0;
    bool drawsOwnTargets_ = false;
};

// Reads back what StreamRecording wrote.
class StreamReader {
public:
    StreamReader(const uint8_t* data, size_t size) : at_(data), end_(data + size) {}
    bool atEnd() const { return at_ == end_; }
    uint8_t opcode() { return *at_++; }
    template <class T>
    T get() {
        T value;
        std::memcpy(&value, at_, sizeof(T));
        at_ += sizeof(T);
        return value;
    }
    // A block of `size` bytes, valid while the recording is.
    const uint8_t* block(size_t size) {
        const uint8_t* start = at_;
        at_ += size;
        return start;
    }

private:
    const uint8_t* at_;
    const uint8_t* end_;
};

void StreamRecording::replay(SubStream& target) const {
    StreamReader in(bytes_.data(), bytes_.size());
    std::vector<Vec4> cube;
    std::vector<LightDesc> lights;
    std::vector<BoneMatrix> bones;
    std::vector<uint16_t> map;
    while (!in.atEnd()) {
        switch (static_cast<Op>(in.opcode())) {
        case Op::Lighting: {
            const int count = in.get<int>();
            cube.resize(kAmbientCubeSides);
            std::memcpy(cube.data(), in.block(sizeof(Vec4) * kAmbientCubeSides), sizeof(Vec4) * kAmbientCubeSides);
            lights.resize(static_cast<size_t>(count));
            std::memcpy(lights.data(), in.block(sizeof(LightDesc) * lights.size()), sizeof(LightDesc) * lights.size());
            target.setLighting(cube.data(), count, lights.data());
            break;
        }
        case Op::EyeParams: target.setEyeParams(in.get<EyeShaderParams>()); break;
        case Op::Glint: target.setGlint(in.get<EyeGlintDraw>()); break;
        case Op::ColorStream: {
            const bool present = in.get<bool>();
            ColorStream stream;
            if (present) stream = in.get<ColorStream>();
            target.setColorStream(present ? &stream : nullptr);
            break;
        }
        case Op::Groupable: target.setGroupable(in.get<bool>()); break;
        case Op::Shadow: {
            const bool present = in.get<bool>();
            ShadowState shadow;
            if (present) shadow = in.get<ShadowState>();
            target.setShadow(present ? &shadow : nullptr);
            break;
        }
        case Op::DrawDynamic: {
            const auto* vertices = in.get<const DynamicVertex*>();
            const uint32_t vertexCount = in.get<uint32_t>();
            const auto* indices = in.get<const uint16_t*>();
            const uint32_t indexCount = in.get<uint32_t>();
            target.drawDynamic(vertices, vertexCount, indices, indexCount);
            break;
        }
        case Op::Bind: target.bind(in.get<BindToken>()); break;
        case Op::ColorModulation: {
            float rgba[4];
            std::memcpy(rgba, in.block(sizeof rgba), sizeof rgba);
            target.setColorModulation(rgba);
            break;
        }
        case Op::ModelMatrix: target.setModelMatrix(in.get<BoneMatrix>()); break;
        case Op::BonePalette: {
            const int count = in.get<int>();
            bones.resize(static_cast<size_t>(count));
            std::memcpy(bones.data(), in.block(sizeof(BoneMatrix) * bones.size()), sizeof(BoneMatrix) * bones.size());
            target.setBonePalette(bones.data(), count);
            break;
        }
        case Op::BoneMap: {
            const int count = in.get<int>();
            map.resize(static_cast<size_t>(count));
            std::memcpy(map.data(), in.block(sizeof(uint16_t) * map.size()), sizeof(uint16_t) * map.size());
            target.setBoneMap(count ? map.data() : nullptr, count);
            break;
        }
        case Op::NumBoneWeights: target.setNumBoneWeights(in.get<int>()); break;
        case Op::DrawGeometry: {
            const GeometryHandle geometry = in.get<GeometryHandle>();
            const uint32_t baseVertex = in.get<uint32_t>();
            const uint32_t firstIndex = in.get<uint32_t>();
            const uint32_t indexCount = in.get<uint32_t>();
            target.drawGeometry(geometry, baseVertex, firstIndex, indexCount);
            break;
        }
        case Op::MorphWeights: {
            const GeometryHandle geometry = in.get<GeometryHandle>();
            const uint32_t group = in.get<uint32_t>();
            float weights[4];
            std::memcpy(weights, in.block(sizeof weights), sizeof weights);
            target.morphWeights(geometry, group, weights, in.get<uint32_t>());
            break;
        }
        }
    }
}

}   // namespace sr
