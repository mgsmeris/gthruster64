// What the material code needs to know about a shader: its name and its parameter list with the type of each
// parameter. The real source is the stock shader DLLs (stdshader_dx9.dll and the game's own: IShader::GetNumParams,
// GetParamName, GetParamType); a test supplies the same data without loading them.
#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace g64ms {

// ShaderParamType_t of the shader DLLs, in their numbering.
enum class ShaderParamType : int {
    Texture = 0,
    Integer,
    Color,
    Vec2,
    Vec3,
    Vec4,
    EnvMap,   // obsolete, never initialised
    Float,
    Bool,
    FourCC,
    Matrix,
    Material,
    String,
    Matrix4x2,
};

// A parameter the material file does not set starts undefined, as stock's ParseMaterialVars creates it; the shader's
// declared default string (GetParamDefault) is help text for the tools and never becomes a value.
struct ShaderParamDef {
    std::string name;   // "$basetexture"
    ShaderParamType type = ShaderParamType::Texture;
};

class IShader;

struct ShaderDef {
    std::string name;
    IShader* shader = nullptr;   // the shader object in its DLL; null for a catalog made from data
    std::vector<ShaderParamDef> params;
};

class ShaderCatalog {
public:
    virtual ~ShaderCatalog() = default;
    // Case-insensitive; null when no loaded shader DLL has the shader. Callable from any thread once the catalog is filled.
    virtual const ShaderDef* find(std::string_view name) const = 0;
};

class MapShaderCatalog final : public ShaderCatalog {
public:
    void add(ShaderDef def);
    const ShaderDef* find(std::string_view name) const override;

private:
    std::map<std::string, ShaderDef> byLowerName_;
};

}   // namespace g64ms
