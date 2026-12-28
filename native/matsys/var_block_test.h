// VarBlock::capture against the copy of every variable it replaces: random changes to a material, by every setter, by a model draw's
// unreported tint, by reloads and changes of its shader, and writes of shaders into the blocks, with many blocks in flight. Each block
// must equal a full copy, bit for bit, when it is made and for as long as it is held, and hold the same textures in the same order.
#pragma once
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "material.h"
#include "material_dict.h"
#include "render/textures/gmod_interfaces.h"
#include "var_block.h"

namespace g64ms::varblocktest {

using Check = void (*)(bool ok, const char* what, int line);

// Only its reference count is used.
class CountedTexture final : public g64tex::gmod::ITexture {
public:
    int references = 0;
    g64ms::ITexture* front() { return reinterpret_cast<g64ms::ITexture*>(static_cast<g64tex::gmod::ITexture*>(this)); }

    const char* GetName() const override { return "counted"; }
    int GetMappingWidth() const override { return 64; }
    int GetMappingHeight() const override { return 64; }
    int GetActualWidth() const override { return 64; }
    int GetActualHeight() const override { return 64; }
    int GetNumAnimationFrames() const override { return 1; }
    bool IsTranslucent() const override { return false; }
    bool IsMipmapped() const override { return false; }
    void GetLowResColorSample(float, float, float*) const override {}
    void* GetResourceData(uint32_t, size_t*) const override { return nullptr; }
    void IncrementReferenceCount() override { ++references; }
    void DecrementReferenceCount() override { --references; }
    void SetTextureRegenerator(g64tex::gmod::ITextureRegenerator*) override {}
    void Download(g64tex::gmod::Rect*, int) override {}
    int GetApproximateVidMemBytes() const override { return 0; }
    bool IsError() const override { return false; }
    bool IsVolumeTexture() const override { return false; }
    int GetMappingDepth() const override { return 1; }
    int GetActualDepth() const override { return 1; }
    g64tex::ImageFormat GetImageFormat() const override { return {}; }
    g64tex::gmod::NormalDecodeMode GetNormalDecodeMode() const override { return {}; }
    bool IsRenderTarget() const override { return false; }
    bool IsCubeMap() const override { return false; }
    bool IsNormalMap() const override { return false; }
    bool IsProcedural() const override { return false; }
    void DeleteIfUnreferenced() override {}
    void SwapContents(g64tex::gmod::ITexture*) override {}
    unsigned int GetFlags() const override { return 0; }
    void ForceLODOverride(int) override {}
    bool SaveToFile(const char*) override { return false; }
};

// Notes what the blocks retain.
struct NotedTextures final : TextureServices {
    std::vector<ITexture*> retained;
    std::map<ITexture*, int> held;
    ITexture* load(const char*, const char*, int) override { return nullptr; }
    ITexture* loadCubeMap(const char*, int) override { return nullptr; }
    bool awaitHeader(ITexture*) override { return true; }
    ShaderApiTextureHandle apiHandle(ITexture*, int, int) override { return {}; }
    void markBound(ITexture*) override {}
    void actualSize(ITexture*, int& width, int& height) override { width = height = 64; }
    void retain(ITexture* texture) override {
        retained.push_back(texture);
        ++held[texture];
    }
    void release(ITexture* texture) override { --held[texture]; }
    ShaderApiTextureHandle apiDepthHandle(ITexture*) override { return {}; }
};

struct StateRuntime final : MaterialShaderRuntime {
    void initialiseMaterial(Material& material) override {
        auto state = std::make_shared<ShaderRenderState>();
        state->groups[0].passCount = 1;
        material.setRenderState(std::move(state));
    }
    void drawMesh(Material&, int) override {}
};

struct NamedFiles final : VmtFileSource {
    std::map<std::string, std::string> files;
    bool read(std::string_view path, std::vector<char>& bytes) override {
        const auto file = files.find(std::string(path));
        if (file == files.end()) return false;
        bytes.assign(file->second.begin(), file->second.end());
        return true;
    }
};

// What the capture did before: every variable copied, in order, with its texture or the variables of its material.
struct FullCopy {
    std::unique_ptr<MaterialVar[]> vars;
    size_t count = 0;
    std::vector<ITexture*> textures;
    std::map<size_t, std::unique_ptr<FullCopy>> materials;

    explicit FullCopy(Material& material, bool withMaterials = true) : vars(std::make_unique<MaterialVar[]>(material.varCount())), count(material.varCount()) {
        for (size_t i = 0; i < count; ++i) {
            vars[i].takeName(*material.varAt(i));
            vars[i].assignValue(*material.varAt(i));
            if (ITexture* texture = vars[i].storedTexture(); texture && texture != kLocalCubemapTexture) textures.push_back(texture);
            IMaterial* stored = vars[i].storedMaterial();
            if (!stored) continue;
            vars[i].replaceMaterial(nullptr);
            auto* held = static_cast<Material*>(static_cast<IMaterialInternal*>(stored));
            if (!withMaterials || held->varCount() == 0) continue;
            const auto& inner = materials[i] = std::make_unique<FullCopy>(*held, false);
            textures.insert(textures.end(), inner->textures.begin(), inner->textures.end());
        }
    }
};

inline bool sameValue(MaterialVar& a, MaterialVar& b) {
    if (std::strcmp(a.GetName(), b.GetName()) != 0 || a.GetNameAsSymbol() != b.GetNameAsSymbol()) return false;
    if (a.m_typeBits != b.m_typeBits || a.m_intVal != b.m_intVal || std::memcmp(a.m_VecVal, b.m_VecVal, sizeof a.m_VecVal) != 0) return false;
    if (!a.m_pStringVal != !b.m_pStringVal || (a.m_pStringVal && std::strcmp(a.m_pStringVal, b.m_pStringVal) != 0)) return false;
    if (a.storedTexture() != b.storedTexture() || std::memcmp(&a.GetMatrixValue(), &b.GetMatrixValue(), sizeof(VMatrix)) != 0) return false;
    uint32_t typeA, typeB;
    void *dataA, *dataB;
    a.GetFourCCValue(&typeA, &dataA);
    b.GetFourCCValue(&typeB, &dataB);
    return typeA == typeB && dataA == dataB;
}

inline bool same(IMaterialVar** params, size_t count, const FullCopy& full) {
    if (count != full.count) return false;
    for (size_t i = 0; i < count; ++i) {
        auto& copy = static_cast<MaterialVar&>(*params[i]);
        if (copy.GetOwningMaterial() || !sameValue(copy, full.vars[i])) return false;
        const auto inner = full.materials.find(i);
        IMaterial* shown = copy.storedMaterial();
        if (!shown != (inner == full.materials.end())) return false;
        if (shown && !same(shown->GetShaderParams(), inner->second->count, *inner->second)) return false;
    }
    return true;
}

class Trial {
public:
    explicit Trial(Check check) : check_(check) {
        constexpr ShaderParamType kInteger = ShaderParamType::Integer;
        for (const char* name : {"Many", "More", "Wireframe"}) {
            ShaderDef def;
            def.name = name;
            def.params = {{"$flags", kInteger}, {"$flags_defined", kInteger}, {"$flags2", kInteger}, {"$flags_defined2", kInteger},
                          {"$color", ShaderParamType::Color}, {"$alpha", ShaderParamType::Float}, {"$basetexture"}};
            const int own = def.name == "Many" ? 80 : def.name == "More" ? 95 : 0;
            for (int i = 0; i < own; ++i) def.params.push_back({"$p" + std::to_string(i)});
            catalog_.add(std::move(def));
        }
        files_.files["materials/a.vmt"] = "\"Many\" { \"$alpha\" 1 \"$p1\" \"text\" \"$p2\" \"[1 2 3]\" \"$p3\" 4 \"$own\" 0.5 \"$p4\" \"center .5 .5 scale 1 1 rotate 0 translate 0 0\" }";
        files_.files["materials/b.vmt"] = "\"Many\" { \"$p5\" \"other\" }";
        files_.files["materials/part.vmt"] = "\"Subrect\" { \"$Material\" \"a\" \"$Pos\" \"0 0\" \"$Size\" \"32 32\" \"$x\" 1 \"$y\" 2 }";
        dict_ = std::make_unique<MaterialDict>(files_, catalog_);
        dict_->setShaderRuntime(&runtime_);
        for (size_t i = 0; i < std::size(materials_); ++i) {
            materials_[i] = dict_->find(i == 0 ? "a" : "b", "x", true);
            materials_[i]->IncrementReferenceCount();
            materials_[i]->Precache();
        }
        part_ = dict_->find("part", "x", true);
    }

    void run() {
        constexpr int kSteps = 60000;
        for (int step = 0; step < kSteps; ++step) {
            for (int changes = below(4); changes > 0; --changes) change(*materials_[below(4) == 0]);
            if (below(4000) == 0) reload(*materials_[below(2)]);
            if (below(3) == 0) check_(part_->varCount() > 0 && (write(*part_->varAt(below(static_cast<int>(part_->varCount())))), true), "a part's own variable", __LINE__);
            if (below(8) == 0) materials_[0]->releasePublishedVars();
            capture(*materials_[below(5) == 0]);
            if (!inFlight_.empty() && below(6) == 0) writeAsShader(inFlight_[below(static_cast<int>(inFlight_.size()))]);
            // Bursts of blocks in flight, and moments with none.
            const size_t keep = static_cast<size_t>(step / 2000 % 5) * 25;
            while (inFlight_.size() > keep) giveBack(below(static_cast<int>(inFlight_.size())));
        }
        while (!inFlight_.empty()) giveBack(0);
        for (Material* material : materials_) material->releasePublishedVars();
        for (const auto& [texture, count] : textures_.held) check_(count == 0, "every texture is given back", __LINE__);
        std::printf("var blocks: %d captured, %d written into by a shader, %zu textures retained: checked\n", captured_, written_, retained_);
        cost();
    }

private:
    struct InFlight {
        VarBlock* block;
        FullCopy full;
    };

    int below(int limit) { return static_cast<int>(random_() % static_cast<unsigned>(limit)); }
    float number() {
        static constexpr float kOdd[] = {0.0f, -0.0f, 1.0f, 0.5f, 1e30f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
        return below(3) == 0 ? kOdd[below(4)] : below(40) == 0 ? kOdd[below(7)] : static_cast<float>(below(2000)) / 100.0f;
    }

    void write(MaterialVar& var) {
        static constexpr const char* kTexts[] = {"", "1", "1.5", "[1 2 3 4]", "models/player/a_long_name_that_needs_memory_of_its_own", "scale", "env_cubemap"};
        switch (below(14)) {
            case 0: var.SetFloatValue(below(20) == 0 ? std::numeric_limits<float>::quiet_NaN() : static_cast<float>(below(100))); break;
            case 1: var.SetIntValue(below(5)); break;
            case 2: var.SetStringValue(kTexts[below(static_cast<int>(std::size(kTexts)))]); break;
            case 3: var.SetFourCCValue(static_cast<uint32_t>(below(3)), &random_); break;
            case 4: var.SetVecValue4(number(), number(), number(), number()); break;
            case 5: var.SetVecValue3(number(), number(), number()); break;
            case 6: var.SetVecValue2(number(), number()); break;
            case 7: var.SetTextureValue(texture()); break;
            case 8: var.SetMaterialValue(below(4) == 0 ? nullptr : static_cast<IMaterialInternal*>(materials_[1])); break;
            case 9: var.SetUndefined(); break;
            case 10: {
                VMatrix matrix{};
                for (auto& row : matrix.m)
                    for (float& value : row) value = static_cast<float>(below(3));
                var.SetMatrixValue(matrix);
                break;
            }
            case 11: var.SetVecComponentValue(static_cast<float>(below(50)), below(5)); break;
            case 12: var.SetValueAutodetectType(kTexts[1 + below(static_cast<int>(std::size(kTexts)) - 1)]); break;
            default: var.CopyFrom(materials_[1]->varAt(static_cast<size_t>(below(static_cast<int>(materials_[1]->varCount()))))); break;
        }
    }
    ITexture* texture() { return below(8) == 0 ? kLocalCubemapTexture : pictures_[below(static_cast<int>(std::size(pictures_)))].front(); }

    void change(Material& material) {
        const float color[3] = {static_cast<float>(below(3)), 1.0f, static_cast<float>(below(2))};
        switch (below(12)) {
            case 0: material.modulateUnreported(color, static_cast<float>(below(3)) / 2.0f); break;
            case 1: material.modulateUnreported(nullptr, static_cast<float>(below(3)) / 2.0f); break;
            case 2: material.ColorModulate(color[0], color[1], color[2]); break;
            case 3: material.AlphaModulate(static_cast<float>(below(3)) / 2.0f); break;
            case 4: material.SetMaterialVarFlag(1u << below(20), below(2) == 0); break;
            case 5: material.reportTint(); break;
            default: write(*material.varAt(static_cast<size_t>(below(static_cast<int>(material.varCount()))))); break;
        }
    }

    // What changes more than values: the list of variables, or all of them at once.
    void reload(Material& material) {
        switch (below(6)) {
            case 0: material.Refresh(); break;
            case 1: material.RefreshPreservingMaterialVars(); break;
            case 2: material.SetShader(below(2) == 0 ? "More" : "Many"); break;
            case 3: material.AddMaterialVar(new MaterialVar("$added" + std::to_string(captured_), 9, nullptr)); break;
            case 4: material.RecomputeStateSnapshots(); break;
            default:
                material.buildReplacement(1);
                check_(material.adoptReplacement(1), "a replacement goes in", __LINE__);
                material.dropReplacement();
                break;
        }
    }

    // As QueuedRenderContext::prepareBind.
    void capture(Material& material) {
        VarBlock* block = material.publishedVars();
        if (block && material.tintUnpublished()) material.reportTint();
        const uint32_t changeId = material.GetChangeID();
        if (block && material.publishedChangeId() == changeId) return;
        FullCopy full(material);
        textures_.retained.clear();
        block = VarBlock::capture(material, textures_);
        ++captured_;
        retained_ += textures_.retained.size();
        check_(same(block->params(), block->size(), full), "a block equals a full copy", __LINE__);
        check_(textures_.retained == full.textures, "and holds its textures in the same order", __LINE__);
        check_(block->drawValues().state == material.renderState(), "and the shader state", __LINE__);
        material.publishVars(block, changeId);
        block->addRef();
        inFlight_.push_back({block, std::move(full)});
    }

    // The same write to the block and to the copy it is compared with.
    void writeAsShader(InFlight& draw) {
        const auto index = static_cast<size_t>(below(static_cast<int>(draw.full.count)));
        if (draw.full.materials.count(index)) return;
        const auto before = random_;
        write(static_cast<MaterialVar&>(*draw.block->params()[index]));
        random_ = before;
        write(draw.full.vars[index]);
        // A material written here is the live one, not a copy of its variables: only that it is gone from the next use matters.
        if (draw.full.vars[index].storedMaterial()) {
            draw.block->params()[index]->SetUndefined();
            draw.full.vars[index].SetUndefined();
        }
        ++written_;
    }

    void giveBack(int at) {
        InFlight& draw = inFlight_[static_cast<size_t>(at)];
        check_(same(draw.block->params(), draw.block->size(), draw.full), "a block keeps its values while it is held", __LINE__);
        draw.block->release();
        std::swap(draw, inFlight_.back());
        inFlight_.pop_back();
    }

    // Two changed variables a draw and 200 blocks in flight, as a proxied material in a busy view.
    void cost() {
        Material& material = *materials_[1];
        material.Refresh();
        for (int i = 0; i < 4; ++i) material.varAt(static_cast<size_t>(10 + i))->SetTextureValue(pictures_[i].front());
        constexpr int kDraws = 40000;
        constexpr size_t kInFlight = 200;
        const size_t count = material.varCount();
        const auto change = [&](int draw) {
            material.varAt(20)->SetVecValue3(static_cast<float>(draw), 1.0f, 1.0f);
            material.varAt(21)->SetFloatValue(static_cast<float>(draw));
        };
        std::vector<VarBlock*> ring(kInFlight, nullptr);
        std::vector<std::unique_ptr<MaterialVar[]>> copies(kInFlight);
        for (auto& copy : copies) copy = std::make_unique<MaterialVar[]>(count);
        const auto nanosecondsPerDraw = [&](auto&& draw) {
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < kDraws; ++i) {
                change(i);
                draw(static_cast<size_t>(i) % kInFlight);
            }
            return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / kDraws;
        };
        const double all = nanosecondsPerDraw([&](size_t slot) {
            for (size_t i = 0; i < count; ++i) copies[slot][i].assignValue(*material.varAt(i));
        });
        const double changed = nanosecondsPerDraw([&](size_t slot) {
            if (ring[slot]) ring[slot]->release();
            ring[slot] = VarBlock::capture(material, textures_);
        });
        for (VarBlock* block : ring) block->release();
        std::printf("var blocks: %zu variables, 2 changed a draw: copying all %.0f ns, capture and release %.0f ns\n", count, all, changed);
    }

    Check check_;
    std::mt19937 random_{20261228};
    CountedTexture pictures_[6];
    NamedFiles files_;
    MapShaderCatalog catalog_;
    StateRuntime runtime_;
    NotedTextures textures_;
    std::unique_ptr<MaterialDict> dict_;
    Material* materials_[2] = {};
    Material* part_ = nullptr;
    std::vector<InFlight> inFlight_;
    int captured_ = 0, written_ = 0;
    size_t retained_ = 0;
};

inline void run(Check check) { Trial(check).run(); }

}   // namespace g64ms::varblocktest
