// Fixed-function materials on the D3D12 shader API. Materials that call DrawFlags instead of
// setting shaders ran on D3D9's texture stages. At TakeSnapshot the stage setup is computed
// as the reference does it (CShaderShadowDX8::ConfigureFVFVertexShader, ConfigureAlphaPipe,
// ConfigureCustomFVFVertexShader, ConfigureTextureCoordinates, FlagsToVertexFormat); at the
// draw that setup becomes a vertex and pixel shader pair, generated once per setup.
//
// Not emulated, as at DX level 95 in the reference: texture coordinate generation (compiled
// out there: FIXED_FUNCTION_PIPELINE is not defined), D3D9 fixed fog (the reference uses pixel
// fog for every scene fog mode with ps 2.b). Fixed-function lighting and vertex blending are
// used only by the DX7 fallbacks, which DX level 95 never picks; such draws are lit white.
#pragma once
#include <cstdint>
#include <string>

namespace sa12
{
namespace ff
{
// D3DTEXTUREOP and D3DTA (d3d9types.h)
enum : uint8_t
{
    OP_DISABLE = 1, OP_SELECTARG1, OP_SELECTARG2, OP_MODULATE, OP_MODULATE2X, OP_MODULATE4X, OP_ADD, OP_ADDSIGNED,
    OP_ADDSIGNED2X, OP_SUBTRACT, OP_ADDSMOOTH, OP_BLENDDIFFUSEALPHA, OP_BLENDTEXTUREALPHA, OP_BLENDFACTORALPHA,
    OP_BLENDTEXTUREALPHAPM, OP_BLENDCURRENTALPHA, OP_PREMODULATE, OP_MODULATEALPHA_ADDCOLOR, OP_MODULATECOLOR_ADDALPHA,
    OP_MODULATEINVALPHA_ADDCOLOR, OP_MODULATEINVCOLOR_ADDALPHA, OP_BUMPENVMAP, OP_BUMPENVMAPLUMINANCE, OP_DOTPRODUCT3,
};
enum : uint8_t { TA_DIFFUSE = 0, TA_CURRENT = 1, TA_TEXTURE = 2, TA_TFACTOR = 3, TA_SPECULAR = 4, TA_COMPLEMENT = 0x10, TA_ALPHAREPLICATE = 0x20 };
constexpr unsigned HasConstantColor = 0x80000000u;   // SHADER_HAS_CONSTANT_COLOR (shaderapidx8_global.h)
constexpr int Stages = 8;
enum { ColorOp, ColorArg1, ColorArg2, AlphaOp, AlphaArg1, AlphaArg2 };

inline uint8_t Arg(int a)
{
    switch (a)
    {
    case SHADER_TEXARG_TEXTURE: return TA_TEXTURE;
    case SHADER_TEXARG_ZERO: return TA_SPECULAR | TA_COMPLEMENT;
    case SHADER_TEXARG_ONE: return TA_SPECULAR;
    case SHADER_TEXARG_TEXTUREALPHA: return TA_TEXTURE | TA_ALPHAREPLICATE;
    case SHADER_TEXARG_INVTEXTUREALPHA: return TA_TEXTURE | TA_ALPHAREPLICATE | TA_COMPLEMENT;
    case SHADER_TEXARG_NONE: case SHADER_TEXARG_VERTEXCOLOR: return TA_DIFFUSE;
    case SHADER_TEXARG_SPECULARCOLOR: return TA_SPECULAR;
    case SHADER_TEXARG_CONSTANTCOLOR: return TA_TFACTOR;
    case SHADER_TEXARG_PREVIOUSSTAGE: return TA_CURRENT;
    default: return TA_TEXTURE;
    }
}
inline uint8_t Op(int o)
{
    switch (o)
    {
    case SHADER_TEXOP_MODULATE: return OP_MODULATE;
    case SHADER_TEXOP_MODULATE2X: return OP_MODULATE2X;
    case SHADER_TEXOP_MODULATE4X: return OP_MODULATE4X;
    case SHADER_TEXOP_SELECTARG1: return OP_SELECTARG1;
    case SHADER_TEXOP_SELECTARG2: return OP_SELECTARG2;
    case SHADER_TEXOP_ADD: return OP_ADD;
    case SHADER_TEXOP_SUBTRACT: return OP_SUBTRACT;
    case SHADER_TEXOP_ADDSIGNED2X: return OP_ADDSIGNED2X;
    case SHADER_TEXOP_BLEND_CONSTANTALPHA: return OP_BLENDFACTORALPHA;
    case SHADER_TEXOP_BLEND_PREVIOUSSTAGEALPHA: return OP_BLENDCURRENTALPHA;
    case SHADER_TEXOP_BLEND_TEXTUREALPHA: return OP_BLENDTEXTUREALPHA;
    case SHADER_TEXOP_MODULATECOLOR_ADDALPHA: return OP_MODULATECOLOR_ADDALPHA;
    case SHADER_TEXOP_MODULATEINVCOLOR_ADDALPHA: return OP_MODULATEINVCOLOR_ADDALPHA;
    case SHADER_TEXOP_DOTPRODUCT3: return OP_DOTPRODUCT3;
    case SHADER_TEXOP_DISABLE: return OP_DISABLE;
    default: return OP_MODULATE;
    }
}
inline uint8_t Overbright(const Snapshot& s, int i)
{
    float v = s.overbright[i];
    return v < 2.0f ? OP_MODULATE : v < 4.0f ? OP_MODULATE2X : OP_MODULATE4X;
}
inline void Set(uint8_t* st, uint8_t cop, uint8_t c1, uint8_t c2, uint8_t aop, uint8_t a1, uint8_t a2)
{
    st[ColorOp] = cop; st[ColorArg1] = c1; st[ColorArg2] = c2; st[AlphaOp] = aop; st[AlphaArg1] = a1; st[AlphaArg2] = a2;
}

// CShaderShadowDX8::ConfigureAlphaPipe
inline void AlphaPipe(Snapshot& s, unsigned flags)
{
    bool vertexAlpha = s.vertexAlpha && (flags & SHADER_DRAW_COLOR);
    bool constAlpha = s.constAlpha != 0;
    int last = Stages - 1;
    while (last >= 0 && !(s.texAlphaMask >> last & 1)) --last;
    for (int i = 0; i < Stages; i++)
    {
        uint8_t* st = s.ff[i];
        st[AlphaOp] = OP_MODULATE;
        if (s.texAlphaMask >> i & 1)
        {
            if (i == 0)
            {
                st[AlphaArg1] = TA_TEXTURE;
                st[AlphaArg2] = constAlpha ? TA_TFACTOR : TA_DIFFUSE;
                if (!constAlpha && !vertexAlpha) st[AlphaOp] = OP_SELECTARG1;
                if (constAlpha) constAlpha = false;
                else if (vertexAlpha) vertexAlpha = false;
            }
            else { st[AlphaArg1] = TA_TEXTURE; st[AlphaArg2] = TA_CURRENT; }
            continue;
        }
        if (i > last && !vertexAlpha && !constAlpha)
        {
            st[AlphaArg1] = TA_TEXTURE; st[AlphaArg2] = TA_CURRENT; st[AlphaOp] = OP_DISABLE;
            continue;
        }
        if (i == 0)
        {
            st[AlphaArg1] = TA_TFACTOR; st[AlphaArg2] = TA_DIFFUSE;
            st[AlphaOp] = vertexAlpha ? (constAlpha ? OP_MODULATE : OP_SELECTARG2) : OP_SELECTARG1;
            vertexAlpha = constAlpha = false;
        }
        else
        {
            st[AlphaArg1] = TA_CURRENT;
            if (constAlpha) { st[AlphaArg2] = TA_TFACTOR; constAlpha = false; }
            else if (vertexAlpha) { st[AlphaArg2] = TA_DIFFUSE; vertexAlpha = false; }
            else { st[AlphaArg2] = TA_DIFFUSE; st[AlphaOp] = OP_SELECTARG1; }
        }
    }
}

// CShaderShadowDX8::ConfigureFVFVertexShader (and the custom stage variant)
inline void Stages_(Snapshot& s, unsigned flags)
{
    s.ffModulate = 0;
    if (s.customPipe)
    {
        int n = s.customStages > Stages ? Stages : s.customStages;
        for (int i = 0; i < Stages; i++)
        {
            if (i < n) Set(s.ff[i], Op(s.texOps[i][0][0]), Arg(s.texOps[i][0][1]), Arg(s.texOps[i][0][2]),
                           Op(s.texOps[i][1][0]), Arg(s.texOps[i][1][1]), Arg(s.texOps[i][1][2]));
            else Set(s.ff[i], OP_DISABLE, TA_TEXTURE, TA_CURRENT, OP_DISABLE, TA_TEXTURE, TA_CURRENT);
        }
        return;
    }
    uint8_t* s0 = s.ff[0];
    Set(s0, OP_DISABLE, TA_TEXTURE, TA_DIFFUSE, OP_DISABLE, TA_TEXTURE, TA_DIFFUSE);
    bool vertexColor = (flags & SHADER_DRAW_COLOR) != 0;
    bool constColor = (flags & HasConstantColor) != 0;
    if (s.texEnabled & 1)
    {
        if (!vertexColor) { s0[ColorArg2] = TA_TFACTOR; s0[AlphaArg2] = TA_TFACTOR; constColor = false; }
        s0[ColorOp] = Overbright(s, 0); s0[AlphaOp] = OP_MODULATE;
    }
    else if (vertexColor)
    {
        if (s.overbright[0] < 2.0f)
        {
            if (constColor)
            {
                s0[ColorArg1] = s0[AlphaArg1] = TA_TFACTOR;
                s0[ColorOp] = Overbright(s, 0); s0[AlphaOp] = OP_MODULATE;
                constColor = false;
            }
            else { s0[ColorOp] = OP_SELECTARG2; s0[AlphaOp] = OP_SELECTARG2; }
        }
        else
        {
            // diffuse + diffuse (no 4x overbright in the reference either)
            s0[ColorArg1] = TA_DIFFUSE; s0[ColorOp] = OP_ADD; s0[AlphaOp] = OP_SELECTARG2;
        }
    }
    else
    {
        s0[ColorArg1] = s0[AlphaArg1] = TA_TFACTOR;
        s0[ColorOp] = s0[AlphaOp] = OP_SELECTARG1;
        constColor = false;
    }
    int lastUsed = 0;
    for (int i = 1; i < Stages; i++)
    {
        uint8_t* st = s.ff[i];
        Set(st, OP_DISABLE, TA_TEXTURE, TA_CURRENT, OP_DISABLE, TA_TEXTURE, TA_CURRENT);
        if (!(s.texEnabled >> i & 1))
        {
            if (s.overbright[i] >= 2.0f)
            {
                st[ColorArg1] = st[AlphaArg1] = TA_TFACTOR;
                st[ColorOp] = Overbright(s, i); st[AlphaOp] = OP_MODULATE;
                constColor = false;
                lastUsed = i;
            }
        }
        else
        {
            lastUsed = i;
            st[ColorOp] = Overbright(s, i); st[AlphaOp] = OP_MODULATE;
        }
    }
    if (constColor)
    {
        ++lastUsed;
        if (lastUsed >= Stages) s.ffModulate = 1;     // modulated into the vertex colour
        else Set(s.ff[lastUsed], OP_MODULATE, TA_TFACTOR, TA_CURRENT, OP_MODULATE, TA_TFACTOR, TA_CURRENT);
    }
    if (s.alphaPipe) AlphaPipe(s, flags);
}

// ComputeAggregateShadowState's fixed-function part: stage ops, texture coordinates, vertex format.
inline void Compute(Snapshot& s)
{
    memset(s.ff, 0, sizeof s.ff);
    memset(s.ffTexCoord, 0, sizeof s.ffTexCoord);
    if (!s.ffUsed || s.vs >= 0) { s.ffModulate = 0; return; }
    if (s.alphaPipe) s.texEnabled = uint16_t(s.texEnabled | s.texAlphaMask);
    unsigned flags = s.drawFlags;
    if (s.constColor) flags |= HasConstantColor;
    if (s.lighting) flags |= SHADER_DRAW_NORMAL | SHADER_DRAW_COLOR;
    // FlagsToVertexFormat
    unsigned vf = 0;
    if (flags & SHADER_DRAW_POSITION) vf |= VERTEX_POSITION;
    if (flags & SHADER_DRAW_NORMAL) vf |= VERTEX_NORMAL;
    if (flags & SHADER_DRAW_COLOR) vf |= VERTEX_COLOR;
    if (flags & SHADER_DRAW_SPECULAR) vf |= VERTEX_SPECULAR;
    int tc[VERTEX_MAX_TEXTURE_COORDINATES] = {};
    if (flags & SHADER_TEXCOORD_MASK) tc[0] = 2;
    if (flags & SHADER_LIGHTMAP_TEXCOORD_MASK) tc[1] = 2;
    if (flags & SHADER_SECONDARY_TEXCOORD_MASK) tc[2] = 2;
    s.vertexUsage = MakeVertexFormat(vf, VERTEX_MAX_TEXTURE_COORDINATES, tc, 0, 0);
    Stages_(s, flags);
    // ConfigureTextureCoordinates
    for (int i = 0; i < Stages; i++) s.ffTexCoord[i] = uint8_t(i);
    if (flags & SHADER_DRAW_TEXCOORD0) s.ffTexCoord[0] = 0;
    else if (flags & SHADER_DRAW_LIGHTMAP_TEXCOORD0) s.ffTexCoord[0] = 1;
    else if (flags & SHADER_DRAW_SECONDARY_TEXCOORD0) s.ffTexCoord[0] = 2;
    if (flags & SHADER_DRAW_TEXCOORD1) s.ffTexCoord[1] = 0;
    else if (flags & SHADER_DRAW_LIGHTMAP_TEXCOORD1) s.ffTexCoord[1] = 1;
    else if (flags & SHADER_DRAW_SECONDARY_TEXCOORD1) s.ffTexCoord[1] = 2;
}

// The stages that run: up to the first disabled colour op (D3D9 stops there).
inline int ActiveStages(const Snapshot& s)
{
    int n = 0;
    while (n < Stages && s.ff[n][ColorOp] != OP_DISABLE) n++;
    return n;
}
inline bool StageSamples(const Snapshot& s, int i)
{
    const uint8_t* st = s.ff[i];
    if (st[ColorOp] == OP_BLENDTEXTUREALPHA || st[AlphaOp] == OP_BLENDTEXTUREALPHA) return true;
    bool alphaOn = st[AlphaOp] != OP_DISABLE;
    return (st[ColorArg1] & 0xF) == TA_TEXTURE || (st[ColorArg2] & 0xF) == TA_TEXTURE
        || (alphaOn && ((st[AlphaArg1] & 0xF) == TA_TEXTURE || (st[AlphaArg2] & 0xF) == TA_TEXTURE));
}

// What a draw adds to the snapshot's setup.
struct Variant
{
    uint8_t texType[Stages];   // 2 = 2D, 3 = cube, 4 = volume
    uint8_t xform;             // stages with a texture transform
    uint8_t hasColor, hasSpecular, clipMask;
};

// Vertex shader constants: c0-c3 model-view-projection (columns), c4 + 4 * stage texture
// transforms, c36 the texture factor. Pixel shader: c0 the texture factor.
constexpr int VsConsts = 37, PsConsts = 1;

inline std::string VertexHlsl(const Snapshot& s, const Variant& v, sm3::Info& info)
{
    std::string o;
    o += "// fixed-function emulation\n";
    o += "cbuffer FfVs : register(b0) { int4 ci[16]; uint cb; float4 c[37]; }\n";
    o += "cbuffer D9Fixed : register(b2) { float4 dx_halfpixel; float4 dx_alpharef; float4 dx_fog; float4 dx_fogcolor; float4 dx_clip[6]; }\n";
    int n = ActiveStages(s);
    uint32_t coords = 0;
    for (int i = 0; i < n; i++) coords |= 1u << s.ffTexCoord[i];
    info = {};
    info.pixel = false; info.major = 3;
    o += "struct In\n{\n    float4 pos : POSITION0;\n";
    info.inputs.push_back({ 0, 0, 0 });
    int reg = 1;
    if (v.hasColor) { o += "    float4 col : COLOR0;\n"; info.inputs.push_back({ reg++, 10, 0 }); }
    if (v.hasSpecular) { o += "    float4 spec : COLOR1;\n"; info.inputs.push_back({ reg++, 10, 1 }); }
    for (int k = 0; k < 8; k++)
        if (coords >> k & 1) { o += "    float4 tc" + std::to_string(k) + " : TEXCOORD" + std::to_string(k) + ";\n"; info.inputs.push_back({ reg++, 5, k }); }
    o += "};\nstruct Out\n{\n    precise float4 pos : SV_Position;\n    float4 diff : COLOR0;\n    float4 spec : COLOR1;\n";
    for (int i = 0; i < Stages; i++) o += "    float4 t" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
    if (v.clipMask) o += "    float4 clip0 : SV_ClipDistance0;\n    float2 clip1 : SV_ClipDistance1;\n";
    o += "};\nOut main(In i)\n{\n    Out o;\n    float4 p = float4(i.pos.xyz, 1.0);\n";
    // the sums in sm3hlsl.h's order (d9dp4), for the same depth as the shader materials
    o += "    float4 hx = p * c[0], hy = p * c[1], hz = p * c[2], hw = p * c[3];\n";
    o += "    float4 hp = float4(hx.x + hx.y + hx.z + hx.w, hy.x + hy.y + hy.z + hy.w, hz.x + hz.y + hz.z + hz.w, hw.x + hw.y + hw.z + hw.w);\n";
    // D3D9's defaults for a vertex without them: white diffuse; specular as Valve's arguments
    // expect it (SHADER_TEXARG_ONE is D3DTA_SPECULAR)
    o += std::string("    o.diff = ") + (v.hasColor ? "i.col" : "float4(1, 1, 1, 1)") + ";\n";
    if (s.ffModulate) o += "    o.diff *= c[36];\n";
    o += std::string("    o.spec = ") + (v.hasSpecular ? "i.spec" : "float4(1, 1, 1, 1)") + ";\n";
    for (int i = 0; i < Stages; i++)
    {
        std::string t = "o.t" + std::to_string(i);
        if (i >= n) { o += "    " + t + " = 0;\n"; continue; }
        std::string src = "i.tc" + std::to_string(s.ffTexCoord[i]);
        if (v.xform >> i & 1)
        {
            // D3DTTFF_COUNT3 on (u, v, 1, 0), as the reference sets for non-identity transforms
            std::string b = std::to_string(4 + 4 * i);
            o += "    { float4 u = float4(" + src + ".xy, 1.0, 0.0); " + t + " = float4(dot(u, c[" + b + "]), dot(u, c[" + b + " + 1]), dot(u, c[" + b + " + 2]), 0.0); }\n";
        }
        else o += "    " + t + " = " + src + ";\n";
    }
    if (v.clipMask)
    {
        o += "    float cd[6];\n";
        for (int i = 0; i < 6; i++) o += "    cd[" + std::to_string(i) + "] = " + ((v.clipMask >> i & 1) ? "dot(hp, dx_clip[" + std::to_string(i) + "])" : std::string("1.0")) + ";\n";
        o += "    o.clip0 = float4(cd[0], cd[1], cd[2], cd[3]);\n    o.clip1 = float2(cd[4], cd[5]);\n";
    }
    o += "    o.pos = hp;\n    o.pos.xy += dx_halfpixel.xy * hp.w;\n    return o;\n}\n";
    info.constF = VsConsts;
    return o;
}

inline std::string ArgExpr(uint8_t a, int stage)
{
    std::string x;
    switch (a & 0xF)
    {
    case TA_DIFFUSE: x = "diff"; break;
    case TA_CURRENT: x = stage == 0 ? "diff" : "cur"; break;
    case TA_TEXTURE: x = "tx" + std::to_string(stage); break;
    case TA_TFACTOR: x = "tf"; break;
    case TA_SPECULAR: x = "spec"; break;
    default: x = "cur"; break;
    }
    if (a & TA_ALPHAREPLICATE) x = x + ".aaaa";
    if (a & TA_COMPLEMENT) x = "(1.0 - " + x + ")";
    return x;
}
inline std::string OpExpr(uint8_t op, int stage)
{
    std::string cur = stage == 0 ? "diff" : "cur", tex = "tx" + std::to_string(stage);
    switch (op)
    {
    case OP_SELECTARG1: return "a1";
    case OP_SELECTARG2: return "a2";
    case OP_MODULATE2X: return "a1 * a2 * 2.0";
    case OP_MODULATE4X: return "a1 * a2 * 4.0";
    case OP_ADD: return "a1 + a2";
    case OP_ADDSIGNED: return "a1 + a2 - 0.5";
    case OP_ADDSIGNED2X: return "(a1 + a2 - 0.5) * 2.0";
    case OP_SUBTRACT: return "a1 - a2";
    case OP_ADDSMOOTH: return "a1 + a2 - a1 * a2";
    case OP_BLENDDIFFUSEALPHA: return "lerp(a2, a1, diff.a)";
    case OP_BLENDTEXTUREALPHA: return "lerp(a2, a1, " + tex + ".a)";
    case OP_BLENDFACTORALPHA: return "lerp(a2, a1, tf.a)";
    case OP_BLENDCURRENTALPHA: return "lerp(a2, a1, " + cur + ".a)";
    case OP_MODULATECOLOR_ADDALPHA: return "a1 * a2 + a1.aaaa";
    case OP_MODULATEINVCOLOR_ADDALPHA: return "(1.0 - a1) * a2 + a1.aaaa";
    case OP_DOTPRODUCT3: return "saturate(4.0 * dot(a1.rgb - 0.5, a2.rgb - 0.5)).xxxx";
    default: return "a1 * a2";
    }
}

inline std::string PixelHlsl(const Snapshot& s, const Variant& v, sm3::Info& info)
{
    std::string o;
    o += "// fixed-function emulation\n";
    o += "cbuffer FfPs : register(b1) { int4 ci[16]; uint cb; float4 c[1]; }\n";
    o += "cbuffer D9Fixed : register(b2) { float4 dx_halfpixel; float4 dx_alpharef; float4 dx_fog; float4 dx_fogcolor; float4 dx_clip[6]; }\n";
    int n = ActiveStages(s);
    info = {};
    info.pixel = true; info.major = 3;
    static const char* const texType[] = { "Texture2D", "Texture2D", "Texture2D", "TextureCube", "Texture3D" };
    for (int i = 0; i < n; i++)
    {
        if (!StageSamples(s, i)) continue;
        int t = v.texType[i] >= 2 && v.texType[i] <= 4 ? v.texType[i] : 2;
        info.samplers |= 1u << i; info.samplerType[i] = uint8_t(t);
        o += std::string(texType[t]) + " tex" + std::to_string(i) + " : register(t" + std::to_string(i) + ");\n";
        o += "SamplerState smp" + std::to_string(i) + " : register(s" + std::to_string(i) + ");\n";
    }
    o += "struct In\n{\n    float4 pos : SV_Position;\n    float4 diff : COLOR0;\n    float4 spec : COLOR1;\n";
    for (int i = 0; i < Stages; i++) o += "    float4 t" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
    o += "};\nfloat4 main(In i) : SV_Target0\n{\n    float4 diff = saturate(i.diff), spec = saturate(i.spec), tf = c[0], cur = diff;\n";
    for (int i = 0; i < n; i++)
    {
        if (!(info.samplers >> i & 1)) continue;
        int t = info.samplerType[i];
        std::string id = std::to_string(i);
        o += "    float4 tx" + id + " = tex" + id + ".Sample(smp" + id + ", i.t" + id + (t == 2 ? ".xy" : ".xyz") + ");\n";
    }
    for (int i = 0; i < n; i++)
    {
        const uint8_t* st = s.ff[i];
        o += "    {\n";
        o += "        float4 a1 = " + ArgExpr(st[ColorArg1], i) + ", a2 = " + ArgExpr(st[ColorArg2], i) + ";\n";
        o += "        float4 rc = " + OpExpr(st[ColorOp], i) + ";\n";
        if (st[ColorOp] == OP_DOTPRODUCT3) o += "        float ra = rc.a;\n";
        else if (st[AlphaOp] == OP_DISABLE) o += "        float ra = " + std::string(i == 0 ? "diff" : "cur") + ".a;\n";
        else
        {
            o += "        a1 = " + ArgExpr(st[AlphaArg1], i) + "; a2 = " + ArgExpr(st[AlphaArg2], i) + ";\n";
            o += "        float ra = (" + OpExpr(st[AlphaOp], i) + ").a;\n";
        }
        o += "        cur = saturate(float4(rc.rgb, ra));\n    }\n";
    }
    uint32_t af = s.alphaTest && s.alphaFunc != SHADER_ALPHAFUNC_ALWAYS ? uint32_t(s.alphaFunc) + 1 : 0;
    if (af == 1) o += "    discard;\n";
    else if (af >= 2 && af <= 7)
    {
        static const char* ops[] = { "", "", "<", "==", "<=", ">", "!=", ">=" };
        o += std::string("    if (!(cur.a ") + ops[af] + " dx_alpharef.x)) discard;\n";
    }
    o += "    return cur;\n}\n";
    info.constF = PsConsts;
    info.writesColor = 1;
    return o;
}
}  // namespace ff
}  // namespace sa12
