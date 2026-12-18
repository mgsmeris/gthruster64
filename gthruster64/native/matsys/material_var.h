// MaterialVar: the IMaterialVar implementation. Behaviour follows CMaterialVar in the stock materialsystem.dll
// (setters at RVA 0x27190.., SetValueAutodetectType 0x27DF0, GetStringValue 0x26C10; docs/materialsystem-rewrite.md
// section 3.5). The inline fields of IMaterialVar are kept in step with every setter because the stock
// shaders read them without a call.
#pragma once
#include <memory>
#include <string>
#include <string_view>

#include "gmod/imaterial.h"
#include "vmt.h"

namespace g64ms {

// What a value written in a .vmt looks like when it is a vector: "[ 1 2 3 ]", "{ 255 0 0 }" (divided by 255).
enum class VectorParse : uint8_t { Vector, NotAVector, Error };
VectorParse ParseVectorValue(const char* text, float out[4], int& count);

class MaterialVar final : public IMaterialVar {
public:
    // `owner` is told about every change (slot ReportVarChanged); null for a var that stands alone.
    MaterialVar(std::string_view name, uint16_t symbol, IMaterialInternal* owner);
    ~MaterialVar();
    MaterialVar(const MaterialVar&) = delete;
    MaterialVar& operator=(const MaterialVar&) = delete;

    // The var the stock loader makes for one key of the .vmt (CreateMaterialVarFromKeyValue, RVA 0xD700):
    // ints and floats become number vars, strings become matrix, vector or string vars. Null for empty
    // strings, sections and 64-bit values.
    static std::unique_ptr<MaterialVar> FromVmtNode(const VmtDoc& doc, uint32_t node, IMaterialInternal* owner);

    void setOwner(IMaterialInternal* owner) { owner_ = owner; }

    ITexture* GetTextureValue() override;
    const char* GetName() const override { return name_.c_str(); }
    uint16_t GetNameAsSymbol() const override { return m_nameSymbol; }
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
    IMaterial* GetOwningMaterial() override { return owner_; }
    void SetVecComponentValue(float value, int component) override;
    int GetIntValueInternal() const override { return m_intVal; }
    float GetFloatValueInternal() const override { return m_VecVal[0]; }
    void GetVecValueInternalCopy(float* values, int count) const override;
    const float* GetVecValueInternal() const override { return m_VecVal; }
    int VectorSizeInternal() const override { return vectorComponents(); }

private:
    void setType(MaterialVarType type);
    void setVectorComponentsType(int components);
    void releaseString();
    void storeString(const char* text);
    void changed();

    std::string name_;
    IMaterialInternal* owner_;
    ITexture* texture_ = nullptr;
    IMaterial* material_ = nullptr;
    std::unique_ptr<VMatrix> matrix_;
    uint32_t fourccType_ = 0;
    void* fourccData_ = nullptr;
};

}   // namespace g64ms
