// MaterialVar: the IMaterialVar implementation. Behaviour follows CMaterialVar in the stock materialsystem.dll
// (setters at RVA 0x27190.., SetValueAutodetectType 0x27DF0, GetStringValue 0x26C10; docs/materialsystem-rewrite.md
// section 3.5). The inline fields of IMaterialVar are kept in step with every setter because the stock
// shaders read them without a call.
#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <string_view>

#include "gmod/imaterial.h"
#include "vmt.h"

namespace g64ms {

// The texture value a material's $envmap "env_cubemap" holds (stock materialsystem.dll 0x49FE0): not a texture; binding it
// binds the context's local cubemap. Nothing may reference count or read it.
inline ITexture* const kLocalCubemapTexture = reinterpret_cast<ITexture*>(intptr_t{-1});

// The textures IMaterialVar::GetTextureValue answers with when the var holds none of its own (stock 0x180026ED0): the local cubemap
// for a var that names the environment cubemap, the error texture for anything else. The shader DLL and the client use the result
// without a check. Both are called on whichever thread reads the value.
class TextureFallbacks {
public:
    virtual ITexture* localCubemap() = 0;
    virtual ITexture* errorTexture() = 0;
    // The cubemap that stands in for a missing one (stock 0x4E160).
    virtual ITexture* defaultCubemap() = 0;
    // What stands for the cubemap in a context nobody has bound one in (stock 0x37FB9: the default of the time the system started,
    // before the engine turned HDR on).
    virtual ITexture* startingCubemap() = 0;
    // What the texture reflects on average: the colour in its file's header.
    virtual void reflectivity(ITexture* texture, float& r, float& g, float& b) = 0;
    virtual const char* textureName(ITexture* texture) = 0;

protected:
    ~TextureFallbacks() = default;
};
// The material system gives them once its device exists and takes them away (null) before the device goes, with no other thread
// drawing at either moment. Without them GetTextureValue returns the stored value.
void SetTextureFallbacks(TextureFallbacks* fallbacks);

// What a value written in a .vmt looks like when it is a vector: "[ 1 2 3 ]", "{ 255 0 0 }" (divided by 255).
enum class VectorParse : uint8_t { Vector, NotAVector, Error };
VectorParse ParseVectorValue(const char* text, float out[4], int& count);

class MaterialVar final : public IMaterialVar {
public:
    // `owner` is told about every change (slot ReportVarChanged); null for a var that stands alone.
    MaterialVar(std::string_view name, uint16_t symbol, IMaterialInternal* owner);
    // A copy without an owner: takeName, then assignValue give it a source's name and value.
    MaterialVar() = default;
    ~MaterialVar();
    MaterialVar(const MaterialVar&) = delete;
    MaterialVar& operator=(const MaterialVar&) = delete;

    // The var the stock loader makes for one key of the .vmt (CreateMaterialVarFromKeyValue, RVA 0xD700):
    // ints and floats become number vars, strings become matrix, vector or string vars. Null for empty
    // strings, sections and 64-bit values.
    static std::unique_ptr<MaterialVar> FromVmtNode(const VmtDoc& doc, uint32_t node, IMaterialInternal* owner);

    // The name and symbol of `source`; the text is shared with it.
    void takeName(const MaterialVar& source);
    void setOwner(IMaterialInternal* owner) { owner_ = owner; }
    // The var's place in its owner's list, by which the owner knows what changed (Material::ReportVarChanged).
    void setIndex(size_t index) { index_ = static_cast<uint16_t>(index); }
    size_t index() const { return index_; }
    // For a copy without an owner: every change by a setter sets `written`, which outlives the copy.
    void reportWritesTo(std::atomic<bool>& written) {
        written_ = &written;
        isCopy_ = true;
    }
    // Takes the whole value of `source` (type, numbers, string, texture, material, matrix, FourCC) and reports no change: for a
    // copy without an owner. The string and matrix storage this var already has is reused.
    void assignValue(const MaterialVar& source);

    ITexture* GetTextureValue() override;
    // The error texture, null while the material system has no device.
    static ITexture* ErrorTexture();
    static ITexture* DefaultCubemap();   // null without a device as well
    static ITexture* StartingCubemap();
    // False, with nothing written, unless the var holds a texture and the material system has its device.
    bool textureReflectivity(float& r, float& g, float& b) const;
    // The value as stored, without completing the owning material and without the fallbacks: null unless the var holds a texture,
    // kLocalCubemapTexture for "env_cubemap".
    ITexture* storedTexture() const { return type() == MATERIAL_VAR_TYPE_TEXTURE ? texture_ : nullptr; }
    // The material as stored, without a warning: null unless the var holds one.
    IMaterial* storedMaterial() const { return type() == MATERIAL_VAR_TYPE_MATERIAL ? material_ : nullptr; }
    // Puts `material` in the place of the one the var holds, without a reference: for a copy without an owner (VarBlock).
    void replaceMaterial(IMaterial* material) { material_ = material; }
    // Holds a reference on the texture the var has now until it gets another value, for a texture that may go before the var does.
    void keepTexture();
    // Drops what the var holds references on without touching it: the teardown, where it may be gone already.
    void forgetKept() { keepsTexture_ = keepsMaterial_ = false; }
    // Gives back the references the var holds on its texture or material, as its end does. What is left to do at its end is to
    // free its memory, which any thread may do.
    void dropKept();
    const char* GetName() const override { return name_ ? name_->c_str() : ""; }
    uint16_t GetNameAsSymbol() const override { return m_nameSymbol; }
    // The write of SetFloatValue and SetVecValue without the report to the owner; false when the value was there already.
    bool storeFloat(float value);
    bool storeVector(const float* values, int count);
    void SetFloatValue(float value) override;
    void SetIntValue(int value) override;
    void SetStringValue(const char* value) override;
    const char* GetStringValue() const override;
    void SetFourCCValue(uint32_t type, void* data) override;
    void GetFourCCValue(uint32_t* type, void** data) override;
    void SetVecValue4(float x, float y, float z, float w) override;
    void SetVecValue3(float x, float y, float z) override;
    void SetVecValue2(float x, float y) override;
    void SetVecValue(const float* values, int count) override;
    void GetLinearVecValue(float* values, int count) const override;
    void SetTextureValue(ITexture* texture) override;
    IMaterial* GetMaterialValue() override;
    void SetMaterialValue(IMaterial* material) override;
    bool IsDefined() const override { return type() != MATERIAL_VAR_TYPE_UNDEFINED; }
    void SetUndefined() override;
    void SetMatrixValue(const VMatrix& matrix) override;
    const VMatrix& GetMatrixValue() override;
    bool MatrixIsIdentity() const override;
    void CopyFrom(IMaterialVar* source) override;
    void SetValueAutodetectType(const char* value) override;
    IMaterial* GetOwningMaterial() override { return owner(); }
    void SetVecComponentValue(float value, int component) override;
    int GetIntValueInternal() const override { return m_intVal; }
    float GetFloatValueInternal() const override { return m_VecVal[0]; }
    void GetVecValueInternalCopy(float* values, int count) const override;
    const float* GetVecValueInternal() const override { return m_VecVal; }
    int VectorSizeInternal() const override { return vectorComponents(); }

private:
    void setType(MaterialVarType type);
    void clearNumbers();
    void setVectorComponentsType(int components);
    void releaseString();
    void storeString(const char* text);
    void changed();
    IMaterialInternal* owner() const { return isCopy_ ? nullptr : owner_; }

    std::shared_ptr<const std::string> name_;   // never changes: copies of the var on other threads read it too
    union {
        IMaterialInternal* owner_ = nullptr;
        std::atomic<bool>* written_;   // of a copy (isCopy_)
    };
    ITexture* texture_ = nullptr;
    IMaterial* material_ = nullptr;
    std::unique_ptr<VMatrix> matrix_;
    uint32_t fourccType_ = 0;
    // Whether the var holds a reference on texture_ or material_ (stock 0x25BF0 gives it back). A copy made by assignValue holds none.
    bool keepsTexture_ : 1 = false;
    bool keepsMaterial_ : 1 = false;
    bool isCopy_ : 1 = false;
    uint16_t index_ = 0;
    void* fourccData_ = nullptr;
};
static_assert(sizeof(MaterialVar) <= 104, "a draw reads a hundred of them, each from memory of its own");

}   // namespace g64ms
