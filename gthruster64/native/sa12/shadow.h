// Shadow state of the D3D12 shader API: what IShaderShadow records while a material builds a
// snapshot, kept as Source's own enums (mapped to D3D12 when a pipeline is made, so that the
// reverse-depth setting and the render target formats are applied then). Included by
// shaderapi12.cpp after the interface headers.
#pragma once
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sa12
{
// One snapshot: plain bytes (compared and hashed as such), so every field is set explicitly.
struct Snapshot
{
    // depth
    uint8_t zFunc, zTest, zWrite, polyOffset;
    // writes and blending
    uint8_t colorWrite, alphaWrite, blend, blendSeparate;
    uint8_t src, dst, op, srcA;
    uint8_t dstA, opA, alphaTest, alphaFunc;
    uint8_t alphaRef, fill, cull, alphaToCoverage;
    // stencil
    uint8_t stencil, stencilFunc, stencilPass, stencilFail;
    uint8_t stencilZFail, stencilRef, pad0, pad1;
    uint32_t stencilMask, stencilWriteMask;
    // output and samplers (one bit per sampler)
    uint8_t srgbWrite, fog, fogGammaOff, pad2;
    uint16_t texEnabled, srgbRead, shadowFilter, pad3;
    // shaders: interned file names and static combo indices
    int32_t vs, ps, vsStatic, psStatic;
    uint64_t vertexUsage;
    uint32_t morphUsage, drawFlags;
    // fixed-function state, kept for materials that ask for it
    uint8_t lighting, specular, vertexBlend, constColor;
    uint8_t constAlpha, vertexAlpha, alphaPipe, customPipe;
    uint8_t customStages, diffuseSource, texGenMask, pad4;
    uint8_t texOps[8][2][3];   // per stage: color and alpha op, arg1, arg2
    float overbright[8];
    // the shadow map's depth bias (IShaderAPI::SetShadowDepthBiasFactors), set when a draw uses SHADER_POLYOFFSET_SHADOW_BIAS
    float shadowSlopeBias, shadowDepthBias;
    // fixed function as D3D9 ran it (computed at TakeSnapshot, ff.h): per stage the D3DTOP and
    // D3DTA values of colour op, arg1, arg2, alpha op, arg1, arg2, and the texture coordinate
    uint8_t texAlphaMask, ffUsed, ffModulate, pad5;
    uint8_t ff[8][6];
    uint8_t ffTexCoord[8];

    bool UsesShaders() const { return vs >= 0; }
};
static_assert(sizeof(Snapshot) % 4 == 0, "snapshot packing");

// Snapshots by content, numbered from 0 (StateSnapshot_t is a short).
class SnapshotTable
{
public:
    // shader file names, interned
    int Name(const char* file)
    {
        if (!file || !*file) return -1;
        std::lock_guard<std::mutex> g(lock);
        auto it = nameIds.find(file);
        if (it != nameIds.end()) return it->second;
        if (names.capacity() < 4096) names.reserve(4096);     // does not move: NameOf reads without the lock (render thread, warm-up)
        int id = int(names.size());
        names.emplace_back(file);
        nameIds.emplace(names.back(), id);
        return id;
    }
    const char* NameOf(int id) const { return id >= 0 && id < int(names.size()) ? names[size_t(id)].c_str() : ""; }

    int Take(const Snapshot& s)
    {
        std::string key(reinterpret_cast<const char*>(&s), sizeof s);
        std::lock_guard<std::mutex> g(lock);
        auto it = ids.find(key);
        if (it != ids.end()) return it->second;
        if (list.size() >= 0x7FFF) return -1;
        if (list.capacity() < 0x7FFF) list.reserve(0x7FFF);   // never moves: Get reads without the lock (render thread)
        int id = int(list.size());
        list.push_back(s);
        ids.emplace(std::move(key), id);
        return id;
    }
    const Snapshot& Get(int id) const
    {
        static Snapshot none{};
        return id >= 0 && id < int(list.size()) ? list[size_t(id)] : none;
    }
    size_t Count() const { return list.size(); }
    void Clear() { std::lock_guard<std::mutex> g(lock); list.clear(); ids.clear(); }

private:
    std::mutex lock;
    std::vector<Snapshot> list;
    std::unordered_map<std::string, int> ids;
    std::vector<std::string> names;
    std::unordered_map<std::string, int> nameIds;
};

// The vertex format a shader asks for, as CMeshMgr::ComputeVertexFormat makes it.
inline VertexFormat_t MakeVertexFormat(unsigned flags, int texCoords, const int* dims, int bones, int userData)
{
    VertexFormat_t f = flags & ~VERTEX_FORMAT_USE_EXACT_FORMAT;
    if (bones > 0) f |= VERTEX_BONEWEIGHT(2);
    f |= VERTEX_USERDATA_SIZE(userData);
    if (texCoords > VERTEX_MAX_TEXTURE_COORDINATES) texCoords = VERTEX_MAX_TEXTURE_COORDINATES;
    for (int i = 0; i < texCoords; i++) f |= VERTEX_TEXCOORD_SIZE(i, dims ? dims[i] : 2);
    return f;
}

// What the shadow state needs from the hardware config.
constexpr int SamplerCount = 16, StageCount = 8;

class Shadow final : public Stub_IShaderShadow<>
{
public:
    SnapshotTable* table = nullptr;
    Snapshot s{};

    void SetDefaultState() override
    {
        memset(&s, 0, sizeof s);
        DepthFunc(SHADER_DEPTHFUNC_NEAREROREQUAL);
        s.zWrite = 1; s.zTest = 1; s.colorWrite = 1; s.alphaWrite = 0;
        s.src = SHADER_BLEND_ONE; s.dst = SHADER_BLEND_ZERO; s.op = SHADER_BLEND_OP_ADD;
        s.srcA = SHADER_BLEND_ONE; s.dstA = SHADER_BLEND_ZERO; s.opA = SHADER_BLEND_OP_ADD;
        AlphaFunc(SHADER_ALPHAFUNC_GEQUAL, 0.7f);
        s.fill = SHADER_POLYMODE_FILL; s.cull = 1;
        s.drawFlags = SHADER_DRAW_POSITION; s.ffUsed = 1;     // the reference's SetDefaultState calls DrawFlags(SHADER_DRAW_POSITION)
        s.vs = s.ps = -1;
        s.fog = SHADER_FOGMODE_DISABLED;
        s.diffuseSource = SHADER_MATERIALSOURCE_MATERIAL;
        s.stencilFunc = SHADER_STENCILFUNC_ALWAYS;
        s.stencilPass = s.stencilFail = s.stencilZFail = SHADER_STENCILOP_KEEP;
        s.stencilMask = s.stencilWriteMask = 0xFFFFFFFF;
        for (int i = 0; i < StageCount; i++)
        {
            s.overbright[i] = 1.0f;
            for (int c = 0; c < 2; c++) { s.texOps[i][c][0] = SHADER_TEXOP_DISABLE; s.texOps[i][c][1] = SHADER_TEXARG_TEXTURE; s.texOps[i][c][2] = SHADER_TEXARG_PREVIOUSSTAGE; }
        }
    }

    void DepthFunc(ShaderDepthFunc_t f) override { s.zFunc = uint8_t(f); }
    void EnableDepthWrites(bool b) override { s.zWrite = b; }
    void EnableDepthTest(bool b) override { s.zTest = b; }
    void EnablePolyOffset(PolygonOffsetMode_t m) override { s.polyOffset = uint8_t(m); }
    void EnableStencil(bool b) override { s.stencil = b; }
    void StencilFunc(ShaderStencilFunc_t f) override { s.stencilFunc = uint8_t(f); }
    void StencilPassOp(ShaderStencilOp_t o) override { s.stencilPass = uint8_t(o); }
    void StencilFailOp(ShaderStencilOp_t o) override { s.stencilFail = uint8_t(o); }
    void StencilDepthFailOp(ShaderStencilOp_t o) override { s.stencilZFail = uint8_t(o); }
    void StencilReference(int r) override { s.stencilRef = uint8_t(r); }
    void StencilMask(int m) override { s.stencilMask = uint32_t(m); }
    void StencilWriteMask(int m) override { s.stencilWriteMask = uint32_t(m); }
    void EnableColorWrites(bool b) override { s.colorWrite = b; }
    void EnableAlphaWrites(bool b) override { s.alphaWrite = b; }
    void EnableBlending(bool b) override { s.blend = b; }
    void BlendFunc(ShaderBlendFactor_t a, ShaderBlendFactor_t b) override { s.src = uint8_t(a); s.dst = uint8_t(b); }
    void EnableAlphaTest(bool b) override { s.alphaTest = b; }
    void AlphaFunc(ShaderAlphaFunc_t f, float ref) override
    {
        s.alphaFunc = uint8_t(f);
        int r = int(ref * 255.0f + 0.5f);
        s.alphaRef = uint8_t(r < 0 ? 0 : r > 255 ? 255 : r);
    }
    void PolyMode(ShaderPolyModeFace_t, ShaderPolyMode_t m) override { s.fill = uint8_t(m); }
    void EnableCulling(bool b) override { s.cull = b; }
    void EnableConstantColor(bool b) override { s.constColor = b; }
    void VertexShaderVertexFormat(unsigned flags, int texCoords, int* dims, int userData) override
    {
        s.ffUsed = 0;
        flags &= ~VERTEX_BONE_INDEX;
        flags |= VERTEX_FORMAT_VERTEX_SHADER;
        s.vertexUsage = MakeVertexFormat(flags, texCoords, dims, 0, userData);
    }
    void SetVertexShader(const char* file, int idx) override { s.vs = table->Name(file); s.vsStatic = idx; }
    void SetPixelShader(const char* file, int idx) override { s.ps = table->Name(file); s.psStatic = idx; }
    void EnableLighting(bool b) override { s.lighting = b; }
    void EnableSpecular(bool b) override { s.specular = b; }
    void EnableSRGBWrite(bool b) override { s.srgbWrite = b; }
    void EnableSRGBRead(Sampler_t i, bool b) override { Bit(s.srgbRead, i, b); }
    void EnableVertexBlend(bool b) override { s.vertexBlend = b; }
    void OverbrightValue(TextureStage_t i, float v) override { if (unsigned(i) < StageCount) s.overbright[i] = v; }
    void EnableTexture(Sampler_t i, bool b) override { Bit(s.texEnabled, i, b); }
    void EnableTexGen(TextureStage_t i, bool b) override { if (unsigned(i) < 8) s.texGenMask = uint8_t(b ? s.texGenMask | (1u << i) : s.texGenMask & ~(1u << i)); }
    void TexGen(TextureStage_t, ShaderTexGenParam_t) override {}
    void EnableCustomPixelPipe(bool b) override { s.customPipe = b; }
    void CustomTextureStages(int n) override { s.customStages = uint8_t(n); }
    void CustomTextureOperation(TextureStage_t i, ShaderTexChannel_t c, ShaderTexOp_t op, ShaderTexArg_t a1, ShaderTexArg_t a2) override
    {
        if (unsigned(i) >= StageCount || unsigned(c) > 1) return;
        s.texOps[i][c][0] = uint8_t(op); s.texOps[i][c][1] = uint8_t(a1); s.texOps[i][c][2] = uint8_t(a2);
    }
    void DrawFlags(unsigned f) override { s.drawFlags = f; s.ffUsed = 1; }
    void EnableAlphaPipe(bool b) override { s.alphaPipe = b; }
    void EnableConstantAlpha(bool b) override { s.constAlpha = b; }
    void EnableVertexAlpha(bool b) override { s.vertexAlpha = b; }
    void EnableTextureAlpha(TextureStage_t i, bool b) override { if (unsigned(i) < 8) s.texAlphaMask = uint8_t(b ? s.texAlphaMask | (1u << i) : s.texAlphaMask & ~(1u << i)); }
    void EnableBlendingSeparateAlpha(bool b) override { s.blendSeparate = b; }
    void BlendFuncSeparateAlpha(ShaderBlendFactor_t a, ShaderBlendFactor_t b) override { s.srcA = uint8_t(a); s.dstA = uint8_t(b); }
    void FogMode(ShaderFogMode_t m) override { s.fog = uint8_t(m); }
    void SetDiffuseMaterialSource(ShaderMaterialSource_t m) override { s.diffuseSource = uint8_t(m); }
    void SetMorphFormat(MorphFormat_t f) override { s.morphUsage = uint32_t(f); }
    void DisableFogGammaCorrection(bool b) override { s.fogGammaOff = b; }
    void EnableAlphaToCoverage(bool b) override { s.alphaToCoverage = b; }
    void SetShadowDepthFiltering(Sampler_t i) override { Bit(s.shadowFilter, i, true); }
    void BlendOp(ShaderBlendOp_t o) override { s.op = uint8_t(o); }
    void BlendOpSeparateAlpha(ShaderBlendOp_t o) override { s.opA = uint8_t(o); }

private:
    static void Bit(uint16_t& m, int i, bool b) { if (unsigned(i) < SamplerCount) m = uint16_t(b ? m | (1u << i) : m & ~(1u << i)); }
};

// IShaderAPI's snapshot queries (CShaderAPIDx8 counterparts).
inline VertexFormat_t AggregateVertexFormat(const SnapshotTable& t, int n, const StateSnapshot_t* ids)
{
    if (n <= 0) return 0;
    if (n == 1) return t.Get(ids[0]).vertexUsage;
    int flags = 0, bones = 0, user = 0, tc[VERTEX_MAX_TEXTURE_COORDINATES] = {};
    for (int i = n; --i >= 0;)
    {
        VertexFormat_t f = t.Get(ids[i]).vertexUsage;
        flags |= VertexFlags(f);
        if (NumBoneWeights(f)) bones = NumBoneWeights(f);
        if (UserDataSize(f)) user = UserDataSize(f);
        for (int j = 0; j < VERTEX_MAX_TEXTURE_COORDINATES; j++) if (TexCoordSize(j, f) > tc[j]) tc[j] = TexCoordSize(j, f);
    }
    return MakeVertexFormat(unsigned(flags), VERTEX_MAX_TEXTURE_COORDINATES, tc, bones, user);
}
}  // namespace sa12
