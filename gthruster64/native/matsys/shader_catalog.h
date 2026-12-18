// What the material code needs to know about a shader: its name and its parameter list with the default
// strings. The real source is the stock shader DLLs (stdshader_dx9.dll and the game's own: IShader::GetNumParams,
// GetParamName, GetParamDefault); a test supplies the same data without loading them.
#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace g64ms {

struct ShaderParamDef {
    std::string name;            // "$basetexture"
    std::string defaultValue;    // "" leaves the var undefined, otherwise the value as the shader declares it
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
    // Case-insensitive; null when no loaded shader DLL has the shader.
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
