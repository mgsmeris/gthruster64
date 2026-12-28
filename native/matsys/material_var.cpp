#include "material_var.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "diag.h"
#include "render/textures/gmod_interfaces.h"

namespace g64ms {

namespace {

g64tex::gmod::ITexture* asTexture(ITexture* texture) { return reinterpret_cast<g64tex::gmod::ITexture*>(texture); }

constexpr int kVecComponents = 4;
constexpr int kMatrixElements = 16;
constexpr float kByteToUnit = 0.003921569f;   // the stock constant for "{ r g b }" colours
constexpr size_t kTextBytes = 512;
constexpr uint8_t kTypeMask = 0x0F;
constexpr uint8_t kComponentShift = 4;
constexpr uint8_t kFakeBit = 0x80;
constexpr float kPi = 3.14159265358979f;

constexpr int kMaxTextureWarnings = 10;

std::atomic<TextureFallbacks*> g_textureFallbacks{nullptr};
std::atomic<int> g_invalidTextureWarnings{0};
std::atomic<int> g_notATextureWarnings{0};
std::atomic<int> g_notAMaterialWarnings{0};

// Counts a warning against the limit; false once the limit is reached.
bool underWarningLimit(std::atomic<int>& count) {
    return count.load(std::memory_order_relaxed) < kMaxTextureWarnings && count.fetch_add(1, std::memory_order_relaxed) < kMaxTextureWarnings;
}

// Stock leaves a value alone that compares neither below nor above the old one (ucomiss, je), so a NaN is never stored over a number.
bool sameNumber(float a, float b) { return !(a < b) && !(a > b); }

// Stock's GammaToLinear (0x6A5E0): a table of 256 steps (0x6A3E0), and from 0.95 on plain white.
float gammaToLinear(float gamma) {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> made{};
        for (size_t i = 0; i < made.size(); ++i) made[i] = static_cast<float>(std::pow(static_cast<double>(static_cast<float>(i) * kByteToUnit), static_cast<double>(2.2f)));
        return made;
    }();
    if (!(gamma >= 0.0f)) return 0.0f;
    return gamma >= 0.95f ? 1.0f : table[static_cast<size_t>(std::lrint(gamma * 255.0f))];
}

bool isBlank(char c) { return c == ' ' || c == '\t'; }

VMatrix identityMatrix() {
    VMatrix m{};
    for (int i = 0; i < 4; ++i) m.m[i][i] = 1.0f;
    return m;
}

VMatrix translation(float x, float y, float z) {
    VMatrix m = identityMatrix();
    m.m[0][3] = x;
    m.m[1][3] = y;
    m.m[2][3] = z;
    return m;
}

VMatrix scaling(float x, float y, float z) {
    VMatrix m = identityMatrix();
    m.m[0][0] = x;
    m.m[1][1] = y;
    m.m[2][2] = z;
    return m;
}

VMatrix rotationZ(float degrees) {
    const float radians = degrees * (kPi / 180.0f);
    VMatrix m = identityMatrix();
    m.m[0][0] = std::cos(radians);
    m.m[0][1] = -std::sin(radians);
    m.m[1][0] = std::sin(radians);
    m.m[1][1] = std::cos(radians);
    return m;
}

VMatrix multiply(const VMatrix& a, const VMatrix& b) {
    VMatrix out{};
    for (int row = 0; row < 4; ++row)
        for (int col = 0; col < 4; ++col)
            for (int k = 0; k < 4; ++k) out.m[row][col] += a.m[row][k] * b.m[k][col];
    return out;
}

// " [ 16 numbers ]" and " center cx cy scale sx sy rotate r translate tx ty": the two matrix spellings.
bool parseMatrix(const char* text, VMatrix& out) {
    float v[kMatrixElements];
    int read = sscanf(text, " [ %f %f %f %f  %f %f %f %f  %f %f %f %f  %f %f %f %f ]", &v[0], &v[1], &v[2], &v[3],
                      &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15]);
    if (read == kMatrixElements) {
        std::memcpy(out.m, v, sizeof(out.m));
        return true;
    }
    float center[2], scale[2], rotate, translate[2];
    read = sscanf(text, " center %f %f scale %f %f rotate %f translate %f %f", &center[0], &center[1], &scale[0],
                  &scale[1], &rotate, &translate[0], &translate[1]);
    if (read != 7) return false;
    VMatrix m = translation(-center[0], -center[1], 0.0f);
    m = multiply(scaling(scale[0], scale[1], 1.0f), m);
    m = multiply(rotationZ(rotate), m);
    m = multiply(translation(center[0] + translate[0], center[1] + translate[1], 0.0f), m);
    out = m;
    return true;
}

}   // namespace

VectorParse ParseVectorValue(const char* text, float out[4], int& count) {
    count = 0;
    const char* p = text;
    while (isBlank(*p)) {
        ++p;
        if (*p == '\n' || *p == '\0') return VectorParse::NotAVector;
    }
    const char open = *p;
    if (open != '[' && open != '{') return VectorParse::NotAVector;
    ++p;
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    for (;;) {
        while (isBlank(*p)) ++p;
        if (*p == '\n' || *p == '\0') {
            if (*p != '}') Warn("Warning in .VMT file: no ']' or '}' found in vector key \"%s\".\n", text);
            break;
        }
        if (*p == ']' || *p == '}') break;
        char* end = nullptr;
        const double value = std::strtod(p, &end);
        if (end == p) {
            Warn("Error in .VMT file: error parsing vector element \"%s\"\n", text);
            return VectorParse::Error;
        }
        out[count++] = static_cast<float>(value);
        p = end;
        if (count == kVecComponents) break;
    }
    if (open == '{') {
        for (int i = 0; i < kVecComponents; ++i) out[i] *= kByteToUnit;
    }
    return count > 0 ? VectorParse::Vector : VectorParse::NotAVector;
}

// Stock's Create functions (0x25F30 to 0x2655D) lower the name before they register it, so Lua's GetKeyValues never shows the spelling
// of the shader ("$BUMPTRANSFORM") or of the file.
MaterialVar::MaterialVar(std::string_view name, uint16_t symbol, IMaterialInternal* owner) : owner_(owner) {
    std::string lowered(name);
    for (char& c : lowered)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    name_ = std::make_shared<const std::string>(std::move(lowered));
    m_nameSymbol = symbol;
}

MaterialVar::~MaterialVar() {
    dropKept();
    releaseString();
}

void MaterialVar::keepTexture() {
    ITexture* texture = storedTexture();
    if (!texture || texture == kLocalCubemapTexture || keepsTexture_) return;
    asTexture(texture)->IncrementReferenceCount();
    keepsTexture_ = true;
}

void MaterialVar::dropKept() {
    const bool texture = keepsTexture_, material = keepsMaterial_;
    forgetKept();
    if (texture) asTexture(texture_)->DecrementReferenceCount();
    if (material) material_->DecrementReferenceCount();
}

void MaterialVar::takeName(const MaterialVar& source) {
    name_ = source.name_;
    m_nameSymbol = source.m_nameSymbol;
}

std::unique_ptr<MaterialVar> MaterialVar::FromVmtNode(const VmtDoc& doc, uint32_t nodeIndex,
                                                      IMaterialInternal* owner) {
    const VmtNode& node = doc.node(nodeIndex);
    std::string_view key = node.key;
    const size_t question = key.rfind('?');
    if (question != std::string_view::npos) key.remove_prefix(question + 1);

    auto var = std::make_unique<MaterialVar>(key, kInvalidVarSymbol, nullptr);
    switch (node.type) {
        case VmtType::Int:
            var->SetIntValue(node.intValue);
            break;
        case VmtType::Float:
            var->SetFloatValue(node.floatValue);
            break;
        case VmtType::String: {
            if (node.text.empty()) return nullptr;
            const std::string text(node.text);
            VMatrix matrix;
            float vec[kVecComponents];
            int count = 0;
            if (parseMatrix(text.c_str(), matrix)) {
                var->SetMatrixValue(matrix);
            } else {
                const VectorParse parsed = ParseVectorValue(text.c_str(), vec, count);
                if (parsed == VectorParse::Error) return nullptr;
                if (parsed == VectorParse::Vector) var->SetVecValue(vec, count);
                else var->SetStringValue(text.c_str());
            }
            break;
        }
        default:
            return nullptr;
    }
    var->setOwner(owner);
    return var;
}

void MaterialVar::setType(MaterialVarType type) {
    if (keepsTexture_ || keepsMaterial_) dropKept();
    m_typeBits = static_cast<uint8_t>((m_typeBits & ~kTypeMask) | type);
}

void MaterialVar::setVectorComponentsType(int components) {
    if (keepsTexture_ || keepsMaterial_) dropKept();
    m_typeBits = static_cast<uint8_t>((m_typeBits & kFakeBit) | MATERIAL_VAR_TYPE_VECTOR |
                                      (components << kComponentShift));
}

void MaterialVar::releaseString() {
    delete[] m_pStringVal;
    m_pStringVal = nullptr;
}

void MaterialVar::storeString(const char* text) {
    const size_t length = std::strlen(text);
    char* copy = new char[length + 1];
    std::memcpy(copy, text, length + 1);
    releaseString();
    m_pStringVal = copy;
}

void MaterialVar::changed() {
    if (isCopy_) written_->store(true, std::memory_order_relaxed);
    else if (owner_) owner_->ReportVarChanged(this);
}

void SetTextureFallbacks(TextureFallbacks* fallbacks) { g_textureFallbacks.store(fallbacks, std::memory_order_release); }

ITexture* MaterialVar::ErrorTexture() {
    TextureFallbacks* fallbacks = g_textureFallbacks.load(std::memory_order_acquire);
    return fallbacks ? fallbacks->errorTexture() : nullptr;
}

ITexture* MaterialVar::StartingCubemap() {
    TextureFallbacks* fallbacks = g_textureFallbacks.load(std::memory_order_acquire);
    return fallbacks ? fallbacks->startingCubemap() : nullptr;
}

ITexture* MaterialVar::DefaultCubemap() {
    TextureFallbacks* fallbacks = g_textureFallbacks.load(std::memory_order_acquire);
    return fallbacks ? fallbacks->defaultCubemap() : nullptr;
}

bool MaterialVar::textureReflectivity(float& r, float& g, float& b) const {
    TextureFallbacks* fallbacks = g_textureFallbacks.load(std::memory_order_acquire);
    ITexture* texture = storedTexture();
    if (!fallbacks || !texture || texture == kLocalCubemapTexture) return false;
    fallbacks->reflectivity(texture, r, g, b);
    return true;
}

// Stock (CMaterialVar slot 0, 0x26ED0) completes the owning material before it reads the value, so a caller that asks for a
// texture straight after finding the var gets the loaded texture: the particle system reads its sprite sheet this way. A var that
// names the environment cubemap answers with the context's local cubemap, and one with no texture with the error texture; stock
// says so on the console, ten times at most for each case.
ITexture* MaterialVar::GetTextureValue() {
    if (owner()) owner_->Precache();
    TextureFallbacks* fallbacks = g_textureFallbacks.load(std::memory_order_acquire);
    if (!fallbacks) return storedTexture();
    if (type() == MATERIAL_VAR_TYPE_TEXTURE) {
        ITexture* texture = texture_ == kLocalCubemapTexture ? fallbacks->localCubemap() : texture_;
        if (texture) return texture;
        if (underWarningLimit(g_invalidTextureWarnings)) Warn("Invalid texture value in CMaterialVar::GetTextureValue\n");
    } else if (underWarningLimit(g_notATextureWarnings)) {
        Warn("Requesting texture value from var \"%s\" which is not a texture value (material: %s)\n", GetName(),
             owner() ? owner_->GetName() : "NULL material");
    }
    return fallbacks->errorTexture();
}

bool MaterialVar::storeFloat(float value) {
    if (type() == MATERIAL_VAR_TYPE_FLOAT && sameNumber(m_VecVal[0], value)) return false;
    std::fill(m_VecVal, m_VecVal + kVecComponents, value);
    m_intVal = static_cast<int>(value);
    setType(MATERIAL_VAR_TYPE_FLOAT);
    return true;
}

void MaterialVar::SetFloatValue(float value) {
    if (storeFloat(value)) changed();
}

void MaterialVar::SetIntValue(int value) {
    if (type() == MATERIAL_VAR_TYPE_INT && m_intVal == value) return;
    std::fill(m_VecVal, m_VecVal + kVecComponents, static_cast<float>(value));
    m_intVal = value;
    setType(MATERIAL_VAR_TYPE_INT);
    changed();
}

void MaterialVar::SetStringValue(const char* value) {
    if (type() == MATERIAL_VAR_TYPE_STRING && m_pStringVal && std::strcmp(m_pStringVal, value) == 0) return;
    storeString(value);
    setType(MATERIAL_VAR_TYPE_STRING);
    m_intVal = std::atoi(value);
    const float number = static_cast<float>(std::strtod(value, nullptr));
    std::fill(m_VecVal, m_VecVal + kVecComponents, number);
    changed();
}

const char* MaterialVar::GetStringValue() const {
    thread_local char buffer[kTextBytes];
    size_t used = 0;
    const auto append = [&](const char* format, auto value) {
        if (used < kTextBytes) used += static_cast<size_t>(std::max(0, snprintf(buffer + used, kTextBytes - used, format, value)));
    };
    switch (type()) {
        case MATERIAL_VAR_TYPE_STRING:
            return m_pStringVal ? m_pStringVal : "";
        case MATERIAL_VAR_TYPE_TEXTURE: {   // the name of the texture it holds now
            if (texture_ == kLocalCubemapTexture) return "env_cubemap";
            TextureFallbacks* fallbacks = g_textureFallbacks.load(std::memory_order_acquire);
            if (fallbacks && texture_) return fallbacks->textureName(texture_);
            return m_pStringVal ? m_pStringVal : "";
        }
        case MATERIAL_VAR_TYPE_FLOAT:
            snprintf(buffer, kTextBytes, "%f", static_cast<double>(m_VecVal[0]));
            return buffer;
        case MATERIAL_VAR_TYPE_INT:
            snprintf(buffer, kTextBytes, "%d", m_intVal);
            return buffer;
        case MATERIAL_VAR_TYPE_VECTOR:
            append("%s", "[ ");
            for (int i = 0; i < vectorComponents(); ++i) append("%f ", static_cast<double>(m_VecVal[i]));
            append("%s", "]");
            return buffer;
        case MATERIAL_VAR_TYPE_MATRIX: {
            append("%s", "[ ");
            if (matrix_) {   // stock prints the columns one after the other
                for (int col = 0; col < 4; ++col)
                    for (int row = 0; row < 4; ++row) append("%.3f ", static_cast<double>(matrix_->m[row][col]));
            }
            append("%s", "]");
            return buffer;
        }
        case MATERIAL_VAR_TYPE_UNDEFINED:
            return "<UNDEFINED>";
        case MATERIAL_VAR_TYPE_MATERIAL:
            return material_ ? material_->GetName() : "<!m_pMaterialValue>";
        default:
            Warn("CMaterialVar::GetStringValue: Unknown material var type\n");
            return "";
    }
}

void MaterialVar::SetFourCCValue(uint32_t type, void* data) {
    fourccType_ = type;
    fourccData_ = data;
    setType(MATERIAL_VAR_TYPE_FOURCC);
    changed();
}

void MaterialVar::GetFourCCValue(uint32_t* type, void** data) {
    const bool valid = this->type() == MATERIAL_VAR_TYPE_FOURCC;
    *type = valid ? fourccType_ : 0;
    *data = valid ? fourccData_ : nullptr;
}

void MaterialVar::SetVecValue4(float x, float y, float z, float w) {
    const float values[kVecComponents] = {x, y, z, w};
    SetVecValue(values, kVecComponents);
}

void MaterialVar::SetVecValue3(float x, float y, float z) {
    const float values[3] = {x, y, z};
    SetVecValue(values, 3);
}

void MaterialVar::SetVecValue2(float x, float y) {
    const float values[2] = {x, y};
    SetVecValue(values, 2);
}

void MaterialVar::SetVecValue(const float* values, int count) {
    if (storeVector(values, count)) changed();
}

bool MaterialVar::storeVector(const float* values, int count) {
    count = std::clamp(count, 0, kVecComponents);
    float padded[kVecComponents] = {};
    std::copy(values, values + count, padded);
    if (type() == MATERIAL_VAR_TYPE_VECTOR && std::equal(padded, padded + kVecComponents, m_VecVal, sameNumber)) return false;
    std::copy(padded, padded + kVecComponents, m_VecVal);
    setVectorComponentsType(count);
    m_intVal = static_cast<int>(m_VecVal[0]);
    return true;
}

// Stock 0x268F0: a scalar goes into every component, and each is taken from gamma space to linear.
void MaterialVar::GetLinearVecValue(float* values, int count) const {
    switch (type()) {
        case MATERIAL_VAR_TYPE_STRING:
        case MATERIAL_VAR_TYPE_TEXTURE:
        case MATERIAL_VAR_TYPE_FOURCC:
        case MATERIAL_VAR_TYPE_MATERIAL:   // the caller's values stay as they are
            Warn("CMaterialVar::GetVecValue: trying to get a vec value for %s which is of type %d\n", GetName(), static_cast<int>(type()));
            return;
        default: break;
    }
    for (int i = 0; i < count; ++i) {
        switch (type()) {
            case MATERIAL_VAR_TYPE_FLOAT: values[i] = gammaToLinear(m_VecVal[0]); break;
            case MATERIAL_VAR_TYPE_VECTOR: values[i] = i < kVecComponents ? gammaToLinear(m_VecVal[i]) : 0.0f; break;
            case MATERIAL_VAR_TYPE_INT: values[i] = gammaToLinear(static_cast<float>(m_intVal)); break;
            case MATERIAL_VAR_TYPE_MATRIX:
            case MATERIAL_VAR_TYPE_UNDEFINED: values[i] = 0.0f; break;
            default: return;
        }
    }
}

void MaterialVar::GetVecValueInternalCopy(float* values, int count) const {
    count = std::clamp(count, 0, kVecComponents);
    std::copy(m_VecVal, m_VecVal + count, values);
}

void MaterialVar::clearNumbers() {
    std::fill(m_VecVal, m_VecVal + kVecComponents, 0.0f);
    m_intVal = 0;
}

void MaterialVar::SetTextureValue(ITexture* texture) {   // 0x27A80
    if (!texture) {
        Warn("CMaterialVar::SetTextureValue is being set to NULL, falling back to error texture!\n");
        texture = ErrorTexture();
    }
    if (type() == MATERIAL_VAR_TYPE_TEXTURE && texture_ == texture) return;
    dropKept();
    texture_ = texture;
    clearNumbers();
    setType(MATERIAL_VAR_TYPE_TEXTURE);
    if (owner()) keepTexture();   // stock holds a reference (0x27B0F): the material the texture came with may go first
    changed();
}

void MaterialVar::assignValue(const MaterialVar& source) {
    dropKept();
    m_intVal = source.m_intVal;
    std::copy(source.m_VecVal, source.m_VecVal + kVecComponents, m_VecVal);
    m_typeBits = source.m_typeBits;
    texture_ = source.texture_;
    material_ = source.material_;
    fourccType_ = source.fourccType_;
    fourccData_ = source.fourccData_;
    if (!source.m_pStringVal) releaseString();
    else if (!m_pStringVal || std::strcmp(m_pStringVal, source.m_pStringVal) != 0) storeString(source.m_pStringVal);
    if (!source.matrix_) {
        matrix_.reset();
    } else {
        if (!matrix_) matrix_ = std::make_unique<VMatrix>();
        *matrix_ = *source.matrix_;
    }
}

IMaterial* MaterialVar::GetMaterialValue() {   // 0x26A50
    if (owner()) owner_->Precache();
    if (type() == MATERIAL_VAR_TYPE_MATERIAL) return material_;
    if (underWarningLimit(g_notAMaterialWarnings))
        Warn("Requesting material value from var \"%s\" which is not a material value (material: %s)\n", GetName(), owner() ? owner_->GetName() : "NULL material");
    return nullptr;
}

// 0x27550: the same material again is no change, and the var holds a reference on the one it has.
void MaterialVar::SetMaterialValue(IMaterial* material) {
    if (type() == MATERIAL_VAR_TYPE_MATERIAL && material_ == material) return;
    if (material) material->IncrementReferenceCount();
    dropKept();
    material_ = material;
    clearNumbers();
    setType(MATERIAL_VAR_TYPE_MATERIAL);
    keepsMaterial_ = material != nullptr;
    changed();
}

void MaterialVar::SetUndefined() {
    if (type() == MATERIAL_VAR_TYPE_UNDEFINED) return;
    setType(MATERIAL_VAR_TYPE_UNDEFINED);
    changed();
}

void MaterialVar::SetMatrixValue(const VMatrix& matrix) {
    if (type() == MATERIAL_VAR_TYPE_MATRIX && matrix_ && std::memcmp(matrix_.get(), &matrix, sizeof matrix) == 0) return;
    if (!matrix_) matrix_ = std::make_unique<VMatrix>();
    *matrix_ = matrix;
    clearNumbers();
    setType(MATERIAL_VAR_TYPE_MATRIX);
    changed();
}

const VMatrix& MaterialVar::GetMatrixValue() {
    static const VMatrix identity = identityMatrix();
    return type() == MATERIAL_VAR_TYPE_MATRIX && matrix_ ? *matrix_ : identity;
}

bool MaterialVar::MatrixIsIdentity() const {
    if (type() != MATERIAL_VAR_TYPE_MATRIX || !matrix_) return true;
    static const VMatrix identity = identityMatrix();
    return std::memcmp(matrix_->m, identity.m, sizeof(identity.m)) == 0;
}

void MaterialVar::CopyFrom(IMaterialVar* source) {
    switch (source->type()) {
        case MATERIAL_VAR_TYPE_FLOAT: SetFloatValue(source->GetFloatValueInternal()); break;
        case MATERIAL_VAR_TYPE_STRING: SetStringValue(source->GetStringValue()); break;
        case MATERIAL_VAR_TYPE_VECTOR: SetVecValue(source->GetVecValueInternal(), source->VectorSizeInternal()); break;
        // Every var of this DLL is a MaterialVar. The stored value is copied, so a var that names the environment cubemap stays one.
        case MATERIAL_VAR_TYPE_TEXTURE: SetTextureValue(static_cast<MaterialVar*>(source)->storedTexture()); break;
        case MATERIAL_VAR_TYPE_INT: SetIntValue(source->GetIntValueInternal()); break;
        case MATERIAL_VAR_TYPE_FOURCC: {
            uint32_t type = 0;
            void* data = nullptr;
            source->GetFourCCValue(&type, &data);
            SetFourCCValue(type, data);
            break;
        }
        case MATERIAL_VAR_TYPE_UNDEFINED: SetUndefined(); break;
        case MATERIAL_VAR_TYPE_MATRIX: SetMatrixValue(source->GetMatrixValue()); break;
        case MATERIAL_VAR_TYPE_MATERIAL: SetMaterialValue(source->GetMaterialValue()); break;
    }
}

void MaterialVar::SetValueAutodetectType(const char* value) {
    char* intEnd = nullptr;
    char* floatEnd = nullptr;
    std::strtol(value, &intEnd, 0);
    const double number = std::strtod(value, &floatEnd);
    if (intEnd < floatEnd && *floatEnd == '\0') {
        SetFloatValue(static_cast<float>(number));
        return;
    }
    if (*intEnd == '\0') {
        SetIntValue(static_cast<int>(std::strtol(value, nullptr, 0)));
        return;
    }
    VMatrix matrix;
    if (parseMatrix(value, matrix)) {
        SetMatrixValue(matrix);
        return;
    }
    float vec[kVecComponents];
    int count = 0;
    if (ParseVectorValue(value, vec, count) == VectorParse::Vector) SetVecValue(vec, count);
    else SetStringValue(value);
}

// Stock 0x281B0, with its two oddities: a component behind the last makes the vector end before it, and the whole number stays.
void MaterialVar::SetVecComponentValue(float value, int component) {
    if (component < 0 || component >= kVecComponents) return;
    if (type() == MATERIAL_VAR_TYPE_VECTOR && sameNumber(m_VecVal[component], value)) return;
    const int count = vectorComponents();   // of a var that was no vector: what an earlier vector left
    if (count < component) std::fill(m_VecVal + count, m_VecVal + component, 0.0f);
    setVectorComponentsType(std::max(count, component));
    m_VecVal[component] = value;
    changed();
}

}   // namespace g64ms
