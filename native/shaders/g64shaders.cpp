// The shader library: material parameters, the combo tables and the pack of compiled shaders
// that the build embeds as a resource.
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <new>
#include "pack_format.h"
#include "shader_support.h"

namespace g64
{
namespace
{
bool EqualsNoCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower((unsigned char)x) == std::tolower((unsigned char)y); });
}

bool RangeInside(uint64_t offset, uint64_t size, size_t total) { return offset <= total && size <= total - offset; }

// The pack is built with the DLL, but a damaged or mismatched resource must not send Bytecode outside it.
bool IsWellFormedPack(const uint8_t* data, size_t size)
{
    if (size < sizeof(PackHeader) || std::memcmp(data, PackHeader::Magic, sizeof(PackHeader::Magic)) != 0)
        return false;
    const PackHeader& header = *reinterpret_cast<const PackHeader*>(data);
    if (!RangeInside(sizeof(PackHeader), uint64_t(header.entryCount) * sizeof(PackEntry), size) ||
        !RangeInside(header.rootSignatureOffset, header.rootSignatureSize, size))
        return false;
    const PackEntry* entries = reinterpret_cast<const PackEntry*>(data + sizeof(PackHeader));
    for (uint32_t i = 0; i < header.entryCount; i++)
    {
        if (!RangeInside(entries[i].offset, entries[i].size, size))
            return false;
        if (i > 0 && !PackEntryLess(entries[i - 1], entries[i]))
            return false;   // Bytecode binary-searches the table
    }
    return true;
}

HMODULE ThisModule()
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ThisModule), &module);
    return module;
}

class ShaderLibrary final : public IShaderLibrary
{
public:
    ShaderLibrary()
    {
        size_t count = 0;
        const IShader* const* classes = ShaderClasses(count);
        m_shaders.assign(classes, classes + count);

        HRSRC resource = FindResourceW(ThisModule(), L"G64PACK", reinterpret_cast<LPCWSTR>(RT_RCDATA));
        if (!resource)
            return;
        HGLOBAL loaded = LoadResource(ThisModule(), resource);
        const uint8_t* data = loaded ? static_cast<const uint8_t*>(LockResource(loaded)) : nullptr;
        const size_t size = SizeofResource(ThisModule(), resource);
        if (data && IsWellFormedPack(data, size))
            m_pack = data;
    }

    size_t ShaderCount() const override { return m_shaders.size(); }
    const IShader* ShaderAt(size_t index) const override { return index < m_shaders.size() ? m_shaders[index] : nullptr; }

    const IShader* Find(std::string_view name) const override
    {
        for (const IShader* shader : m_shaders)
            if (EqualsNoCase(shader->Name(), name))
                return shader;
        return nullptr;
    }

    std::span<const uint8_t> Bytecode(Program program, Stage stage, uint64_t combo) const override
    {
        if (!m_pack)
            return {};
        const PackHeader& header = *reinterpret_cast<const PackHeader*>(m_pack);
        const PackEntry* entries = reinterpret_cast<const PackEntry*>(m_pack + sizeof(PackHeader));
        combo &= StageMask(GetProgram(program).axes, stage);
        PackEntry wanted{ uint32_t(program), uint32_t(stage), combo, 0, 0 };
        const PackEntry* end = entries + header.entryCount;
        const PackEntry* hit = std::lower_bound(entries, end, wanted, PackEntryLess);
        if (hit == end || hit->program != wanted.program || hit->stage != wanted.stage || hit->combo != combo)
            return {};
        return { m_pack + hit->offset, hit->size };
    }

    std::span<const uint8_t> RootSignature() const override
    {
        if (!m_pack)
            return {};
        const PackHeader& header = *reinterpret_cast<const PackHeader*>(m_pack);
        return { m_pack + header.rootSignatureOffset, header.rootSignatureSize };
    }

    void Release() override { delete this; }

private:
    std::vector<const IShader*> m_shaders;
    const uint8_t* m_pack = nullptr;   // null when the resource is missing or malformed: every Bytecode is empty
};
}   // namespace
}   // namespace g64

extern "C" g64::IShaderLibrary* G64CreateShaderLibrary()
{
    return new (std::nothrow) g64::ShaderLibrary();
}
