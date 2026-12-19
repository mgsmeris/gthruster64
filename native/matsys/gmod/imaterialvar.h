// IMaterialVar as GMod x64's materialsystem.dll lays it out (docs/gmod-materialsystem.md section 6, checked
// against the vtable of CMaterialVar at RVA 0xB3420, 34 entries: the 31 interface slots, then class slots).
//
// The overloaded methods are written with distinct names so that the slot order is the order of the
// declarations here. MSVC lays overloads out in reverse declaration order, which is what the stock vtable shows:
// SetVecValue is x4, x3, x2, (pointer, count) at slots 9..12.
//
// The data members are part of the ABI: the stock shader DLLs are built with FAST_MATERIALVAR_ACCESS and read
// m_intVal, m_VecVal and the type bits without a call.
#pragma once
#include <cstddef>
#include <cstdint>

namespace g64ms {

class IMaterial;
class ITexture;

struct VMatrix {
    float m[4][4];
};

enum MaterialVarType : uint8_t {
    MATERIAL_VAR_TYPE_FLOAT = 0,
    MATERIAL_VAR_TYPE_STRING = 1,
    MATERIAL_VAR_TYPE_VECTOR = 2,
    MATERIAL_VAR_TYPE_TEXTURE = 3,
    MATERIAL_VAR_TYPE_INT = 4,
    MATERIAL_VAR_TYPE_FOURCC = 5,
    MATERIAL_VAR_TYPE_UNDEFINED = 6,
    MATERIAL_VAR_TYPE_MATRIX = 7,
    MATERIAL_VAR_TYPE_MATERIAL = 8,
};

constexpr uint16_t kInvalidVarSymbol = 0xFFFF;

class IMaterialVar {
public:
    virtual ITexture* GetTextureValue() = 0;                                      // 0
    virtual const char* GetName() const = 0;                                      // 1
    virtual uint16_t GetNameAsSymbol() const = 0;                                 // 2
    virtual void SetFloatValue(float value) = 0;                                  // 3
    virtual void SetIntValue(int value) = 0;                                      // 4
    virtual void SetStringValue(const char* value) = 0;                           // 5
    virtual const char* GetStringValue() const = 0;                               // 6
    virtual void SetFourCCValue(uint32_t type, void* data) = 0;                   // 7
    virtual void GetFourCCValue(uint32_t* type, void** data) = 0;                 // 8
    virtual void SetVecValue4(float x, float y, float z, float w) = 0;            // 9
    virtual void SetVecValue3(float x, float y, float z) = 0;                     // 10
    virtual void SetVecValue2(float x, float y) = 0;                              // 11
    virtual void SetVecValue(const float* values, int count) = 0;                 // 12
    virtual void GetLinearVecValue(float* values, int count) const = 0;           // 13
    virtual void SetTextureValue(ITexture* texture) = 0;                          // 14
    virtual IMaterial* GetMaterialValue() = 0;                                    // 15
    virtual void SetMaterialValue(IMaterial* material) = 0;                       // 16
    virtual bool IsDefined() const = 0;                                           // 17
    virtual void SetUndefined() = 0;                                              // 18
    virtual void SetMatrixValue(const VMatrix& matrix) = 0;                       // 19
    virtual const VMatrix& GetMatrixValue() = 0;                                  // 20
    virtual bool MatrixIsIdentity() const = 0;                                    // 21
    virtual void CopyFrom(IMaterialVar* source) = 0;                              // 22
    virtual void SetValueAutodetectType(const char* value) = 0;                   // 23
    virtual IMaterial* GetOwningMaterial() = 0;                                   // 24
    virtual void SetVecComponentValue(float value, int component) = 0;            // 25
    virtual int GetIntValueInternal() const = 0;                                  // 26
    virtual float GetFloatValueInternal() const = 0;                              // 27
    virtual void GetVecValueInternalCopy(float* values, int count) const = 0;     // 28  (float*, int)
    virtual const float* GetVecValueInternal() const = 0;                         // 29
    virtual int VectorSizeInternal() const = 0;                                   // 30

    // Fields every implementation shares, at the stock offsets.
    char* m_pStringVal = nullptr;       // +0x08
    int32_t m_intVal = 0;               // +0x10
    float m_VecVal[4] = {};             // +0x14
    uint8_t m_typeBits = MATERIAL_VAR_TYPE_UNDEFINED;   // +0x24: type in bits 0-3, component count in 4-6, fake in 7
    uint8_t m_tempIndex = 0;            // +0x25
    uint16_t m_nameSymbol = kInvalidVarSymbol;          // +0x26

    MaterialVarType type() const { return static_cast<MaterialVarType>(m_typeBits & 0x0F); }
    int vectorComponents() const { return (m_typeBits >> 4) & 7; }

protected:
    ~IMaterialVar() = default;   // not virtual: the stock vtable has no destructor in the interface part
};

static_assert(sizeof(IMaterialVar) == 0x28, "IMaterialVar must be 0x28 bytes: the shaders read its fields inline");
static_assert(offsetof(IMaterialVar, m_pStringVal) == 0x08 && offsetof(IMaterialVar, m_intVal) == 0x10 &&
              offsetof(IMaterialVar, m_VecVal) == 0x14 && offsetof(IMaterialVar, m_typeBits) == 0x24 &&
              offsetof(IMaterialVar, m_nameSymbol) == 0x26, "IMaterialVar field offsets");

}   // namespace g64ms
