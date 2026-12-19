// Direct3D 9 shader bytecode (vs/ps 2.0, 2.x, 3.0) to HLSL for Shader Model 5, stage 2 of
// the D3D12 backend (docs/d3d12-backend.md). The result compiles with D3DCompile to
// vs_5_0 / ps_5_0.
//
// Layout of the result, shared by every shader so that any vertex shader links with any
// pixel shader:
//   b0  D9Vs: int4 ci[16], uint cb (bool constants as bits), float4 c[256]   vertex shader
//   b1  D9Ps: int4 ci[16], uint cb, float4 c[224]                             pixel shader
//       c starts at byte 272, so a draw uploads 272 + 16 * Info::constF bytes.
//   b2  D9Fixed: what D3D9 did for the application (half pixel, alpha ref, fog, clip planes)
//   t0-15/s0-15 pixel samplers; t0-3/s0-3 of the vertex stage for vertex samplers
//   D9Link: SV_Position, TEXCOORD0-15, COLOR0-1, FOG0; the vertex shader writes what it
//           has (the rest is 0); SV_ClipDistance last, for the enabled user clip planes.
//
// D3D9 rules made explicit:
//   - pixel centres: positions move by half a pixel, dx_halfpixel = (1/width, -1/height) of the
//     viewport (a D3D9 vertex at screen x covers the pixel centred at x); vPos = SV_Position - .5;
//   - colours from vs < 3 and into ps < 3 are clamped to [0, 1];
//   - rsq, log, pow work on |x|; nrm of a zero vector is 0;
//   - alpha test, fog (ps < 3) and user clip planes are variants (Options);
//   - depth textures sampled with comparison (shadow mapping) are a variant per sampler.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sm3
{
enum : uint32_t { Fog_None = 0, Fog_Vertex = 1, Fog_Linear = 2, Fog_Exp = 3, Fog_Exp2 = 4 };

struct Options
{
    uint32_t alphaFunc = 0;      // D3DCMPFUNC; 0 or 8 (always) = no alpha test
    uint32_t fog = Fog_None;     // pixel shaders below 3.0
    uint32_t clipMask = 0;       // vertex shaders: enabled user clip planes
    uint32_t shadowMask = 0;     // pixel samplers bound to depth textures (comparison)
    uint32_t softShadows = 0;    // 1: those compares are filtered over a disc (gfx_soft_shadows); only with a shadowMask
    uint32_t reversedZ = 0;      // 1: the depth buffer is reversed (gfx_reversed_z, sa12/depth.h): shadow compares and a written depth are 1 minus the stock value
    uint32_t uintInputs = 0;     // vertex inputs v# fed unsigned integers (UBYTE4)
    uint32_t sintInputs = 0;     // vertex inputs v# fed signed integers (SHORT2, SHORT4)
};

// gfx_soft_shadows: the shadow map compare as the mean of 16 compares over a Poisson disc (the
// set of the OpenGL tutorials' shadow chapter), rotated by interleaved gradient noise (Jimenez 2014) per
// pixel so that the 16 taps do not show as bands. Each tap is itself a bilinear compare. The disc's radius
// is a fixed width in the map: 2.5 texels of a 1024 map, so a larger map keeps the same width in the world.
inline const char* SoftShadowHlsl()
{
    return R"hlsl(
static const float2 d9disc[16] = {
    float2(-0.94201624, -0.39906216), float2(0.94558609, -0.76890725), float2(-0.094184101, -0.92938870), float2(0.34495938, 0.29387760),
    float2(-0.91588581, 0.45771432), float2(-0.81544232, -0.87912464), float2(-0.38277543, 0.27676845), float2(0.97484398, 0.75648379),
    float2(0.44323325, -0.97511554), float2(0.53742981, -0.47373420), float2(-0.26496911, -0.41893023), float2(0.79197514, 0.19090188),
    float2(-0.24188840, 0.99706507), float2(-0.81409955, 0.91437590), float2(0.19984126, 0.78641367), float2(0.14383161, -0.14100790) };
float d9shadow(Texture2D map, SamplerComparisonState cmp, float2 uv, float z)
{
    uint w, h;
    map.GetDimensions(w, h);
    float2 radius = 2.5 * (w / 1024.0) / float2(w, h);
    float angle = 6.2831853 * frac(52.9829189 * frac(dot(vPos.xy, float2(0.06711056, 0.00583715))));
    float2 turn = float2(cos(angle), sin(angle));
    float sum = 0.0;
    [unroll] for (int i = 0; i < 16; i++)
    {
        float2 o = float2(d9disc[i].x * turn.x - d9disc[i].y * turn.y, d9disc[i].x * turn.y + d9disc[i].y * turn.x);
        sum += map.SampleCmpLevelZero(cmp, uv + o * radius, z);
    }
    return sum * (1.0 / 16.0);
}
)hlsl";
}

struct Input { int reg, usage, index; };   // vertex shader inputs, for the input layout

struct Info
{
    bool pixel = false;
    int major = 0, minor = 0;
    std::vector<Input> inputs;
    uint32_t samplers = 0;           // samplers used
    uint8_t samplerType[16] = {};    // 2 = 2D, 3 = cube, 4 = volume
    uint32_t writesColor = 0;        // oC# written
    bool writesDepth = false;
    int constF = 0;                  // float constants read: c0 .. c[constF-1] (all with relative addressing)
    bool constIB = false;            // integer or bool constants read from the constant buffer
};

namespace detail
{
enum RegType
{
    R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_TEXTURE = 3, R_RASTOUT = 4, R_ATTROUT = 5, R_OUTPUT = 6,
    R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10, R_CONST2 = 11, R_CONST3 = 12, R_CONST4 = 13,
    R_CONSTBOOL = 14, R_LOOP = 15, R_TEMPFLOAT16 = 16, R_MISCTYPE = 17, R_LABEL = 18, R_PREDICATE = 19
};
enum Op
{
    NOP = 0, MOV, ADD, SUB, MAD, MUL, RCP, RSQ, DP3, DP4, MIN, MAX, SLT, SGE, EXP, LOG, LIT, DST, LRP, FRC,
    M4x4, M4x3, M3x4, M3x3, M3x2, CALL, CALLNZ, LOOP_, RET, ENDLOOP, LABEL_, DCL, POW, CRS, SGN, ABS, NRM,
    SINCOS, REP, ENDREP, IF, IFC, ELSE, ENDIF, BREAK, BREAKC, MOVA, DEFB, DEFI,
    TEXCOORD = 64, TEXKILL, TEX, EXPP = 78, LOGP, CND, DEF, CMP = 88, BEM, DP2ADD, DSX, DSY, TEXLDD, SETP,
    TEXLDL, BREAKP, PHASE = 0xFFFD, COMMENT = 0xFFFE, END = 0xFFFF
};
// D3DDECLUSAGE names, as semantics of vertex inputs
inline const char* const Usage[] = { "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD",
    "TANGENT", "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE" };

struct Param
{
    uint32_t tok = 0, rel = 0;
    bool hasRel = false;
    int type() const { return int(((tok >> 28) & 7) | ((tok >> 8) & 0x18)); }
    int num() const { return int(tok & 0x7FF); }
    uint32_t swz() const { return (tok >> 16) & 0xFF; }
    uint32_t smod() const { return (tok >> 24) & 0xF; }
    uint32_t mask() const { return (tok >> 16) & 0xF; }
    bool sat() const { return (tok >> 20) & 1; }
    bool centroid() const { return (tok >> 22) & 1; }
};
}

class Translator
{
public:
    Translator(const uint32_t* code, size_t dwords, const Options& o) : m_code(code), m_n(dwords), m_o(o) {}

    bool Run(std::string& out, Info& info, std::string& err)
    {
        using namespace detail;
        if (m_n < 2) return Fail(err, "too short");
        uint32_t ver = m_code[0];
        m_pixel = (ver >> 16) == 0xFFFF;
        if (!m_pixel && (ver >> 16) != 0xFFFE) return Fail(err, "no version token");
        m_major = int((ver >> 8) & 0xFF); m_minor = int(ver & 0xFF);
        if (m_major < 2 || m_major > 3) return Fail(err, "shader model " + std::to_string(m_major) + "." + std::to_string(m_minor) + " not supported");
        info.pixel = m_pixel; info.major = m_major; info.minor = m_minor;

        // pass 1: declarations, definitions, what is used
        if (!Scan(err)) return false;
        // pass 2: code
        m_body = &m_main;
        m_depth = 1;
        size_t p = 1;
        while (p < m_n)
        {
            uint32_t t = m_code[p];
            uint32_t op = t & 0xFFFF;
            if (op == END) break;
            if (op == COMMENT) { p += 1 + ((t >> 16) & 0x7FFF); continue; }
            uint32_t len = (t >> 24) & 0xF;
            if (p + 1 + len > m_n) return Fail(err, "instruction runs past the end");
            if (!Emit(t, m_code + p + 1, len, err)) return false;
            p += 1 + len;
        }
        if (m_inSub) CloseSub();
        Assemble(out);
        info.inputs = m_inputs;
        info.samplers = m_samplerUsed;
        memcpy(info.samplerType, m_samplerType, 16);
        info.writesColor = m_colorOut;
        info.writesDepth = m_depthOut;
        info.constF = m_constF;
        info.constIB = m_constIB;
        return true;
    }

private:
    const uint32_t* m_code; size_t m_n; Options m_o;
    bool m_pixel = false; int m_major = 0, m_minor = 0;
    // declarations
    struct Dcl { int usage = -1, index = 0; bool centroid = false; uint32_t mask = 0xF; };
    Dcl m_in[32], m_out[16];                  // v#, o# (vs3)
    uint8_t m_samplerType[16] = {};
    uint32_t m_samplerUsed = 0;
    std::vector<Input> m_inputs;
    std::string m_defs;                       // def/defi/defb literals
    bool m_defF[256] = {}, m_defI[16] = {}, m_defB[16] = {};
    uint32_t m_temps = 0;                      // r# used (bits, up to 32)
    uint64_t m_tempsHi = 0;
    uint32_t m_vin = 0, m_tin = 0, m_cin = 0;  // inputs read: vs v#, ps t#, ps v#
    uint32_t m_oT = 0, m_oD = 0, m_oUsed = 0, m_colorOut = 0;
    bool m_oPos = false, m_oFog = false, m_oPts = false, m_depthOut = false;
    bool m_vPos = false, m_vFace = false, m_a0 = false, m_aL = false, m_p0 = false;
    // code
    std::string m_main, m_subs, m_protos, *m_body = nullptr;
    bool m_inf = false;   // the shader has an op that can make an infinity (rcp, rsq, log, exp, pow, nrm)
    int m_constF = 0;     // float constants read
    bool m_constIB = false;   // ci[] or cb read
    bool m_inSub = false;
    int m_depth = 1, m_loops = 0;
    std::vector<std::string> m_loopStep;

    static bool Fail(std::string& err, const std::string& why) { err = why; return false; }

    void Line(const std::string& s) { m_body->append(size_t(m_depth) * 4, ' '); *m_body += s; *m_body += '\n'; }

    detail::Param Read(const uint32_t*& t, const uint32_t* end, bool src)
    {
        detail::Param p;
        if (t >= end) return p;
        p.tok = *t++;
        bool relBit = (p.tok >> 13) & 1;
        if (relBit && t < end && (src || m_major >= 3)) { p.hasRel = true; p.rel = *t++; }
        else if (relBit) { p.hasRel = true; p.rel = 0x30000000 /* a0 */; }
        return p;
    }

    bool Scan(std::string& err)
    {
        using namespace detail;
        size_t p = 1;
        while (p < m_n)
        {
            uint32_t t = m_code[p], op = t & 0xFFFF;
            if (op == END) break;
            if (op == COMMENT) { p += 1 + ((t >> 16) & 0x7FFF); continue; }
            uint32_t len = (t >> 24) & 0xF;
            const uint32_t* a = m_code + p + 1;
            const uint32_t* e = a + len;
            if (e > m_code + m_n) return Fail(err, "instruction runs past the end");
            if (op == DCL)
            {
                uint32_t u = a[0];
                Param d; d.tok = a[1];
                int ty = d.type(), n = d.num();
                if (ty == R_SAMPLER) { if (n < 16) m_samplerType[n] = uint8_t((u >> 27) & 0xF); }
                else if (ty == R_INPUT && n < 32) { m_in[n].usage = int(u & 0x1F); m_in[n].index = int((u >> 16) & 0xF); m_in[n].centroid = d.centroid(); m_in[n].mask = d.mask(); }
                else if (ty == R_OUTPUT && n < 16) { m_out[n].usage = int(u & 0x1F); m_out[n].index = int((u >> 16) & 0xF); m_out[n].mask = d.mask(); }
                else if (ty == R_TEXTURE && m_pixel && n < 16) { m_tin |= 1u << n; }
            }
            else if (op == DEF || op == DEFI || op == DEFB)
            {
                Param d; d.tok = a[0];
                int n = d.num();
                char b[200];
                if (op == DEF && n < 256)
                {
                    float f[4]; memcpy(f, a + 1, 16);
                    snprintf(b, sizeof b, "static const float4 cd%d = float4(%s, %s, %s, %s);\n", n, Flt(f[0]).c_str(), Flt(f[1]).c_str(), Flt(f[2]).c_str(), Flt(f[3]).c_str());
                    m_defF[n] = true;
                }
                else if (op == DEFI && n < 16)
                {
                    snprintf(b, sizeof b, "static const int4 cid%d = int4(%d, %d, %d, %d);\n", n, int(a[1]), int(a[2]), int(a[3]), int(a[4]));
                    m_defI[n] = true;
                }
                else if (op == DEFB && n < 16)
                {
                    snprintf(b, sizeof b, "static const bool cbd%d = %s;\n", n, a[1] ? "true" : "false");
                    m_defB[n] = true;
                }
                else b[0] = 0;
                m_defs += b;
            }
            else
            {
                // registers touched
                for (const uint32_t* q = a; q < e; q++)
                {
                    Param r; r.tok = *q;
                    if (!(r.tok & 0x80000000)) continue;   // parameter tokens have bit 31 set
                    Touch(r.type(), r.num());
                    if ((r.tok >> 13) & 1) { if (q + 1 < e && (q[1] & 0x80000000)) { Param x; x.tok = q[1]; Touch(x.type(), x.num()); q++; } else m_a0 = true; }
                }
            }
            p += 1 + len;
        }
        for (int i = 0; i < 32; i++)
            if (!m_pixel && m_in[i].usage >= 0) m_inputs.push_back({ i, m_in[i].usage, m_in[i].index });
        return true;
    }

    void Touch(int ty, int n)
    {
        using namespace detail;
        switch (ty)
        {
        case R_TEMP: if (n < 32) m_temps |= 1u << n; else if (n < 96) m_tempsHi |= 1ull << (n - 32); break;
        case R_INPUT: if (m_pixel) m_cin |= 1u << (n & 31); else m_vin |= 1u << (n & 31); break;
        case 3: if (m_pixel) m_tin |= 1u << (n & 15); else m_a0 = true; break;
        case R_RASTOUT: if (n == 0) m_oPos = true; else if (n == 1) m_oFog = true; else m_oPts = true; break;
        case R_ATTROUT: m_oD |= 1u << (n & 1); break;
        case R_OUTPUT: if (m_major >= 3) m_oUsed |= 1u << (n & 15); else m_oT |= 1u << (n & 15); break;
        case R_COLOROUT: m_colorOut |= 1u << (n & 3); break;
        case R_DEPTHOUT: m_depthOut = true; break;
        case R_SAMPLER: m_samplerUsed |= 1u << (n & 15); break;
        case R_LOOP: m_aL = true; break;
        case R_MISCTYPE: if (n == 0) m_vPos = true; else m_vFace = true; break;
        case R_PREDICATE: m_p0 = true; break;
        default: break;
        }
    }

    static std::string Flt(float f)
    {
        if (f != f) return "asfloat(0x7fc00000)";
        if (f > 3.0e38f) return "asfloat(0x7f800000)";
        if (f < -3.0e38f) return "asfloat(0xff800000)";
        char b[48]; snprintf(b, sizeof b, "%.9g", f);
        std::string s = b;
        if (s.find_first_of(".eE") == std::string::npos) s += ".0";
        return s;
    }

    static const char* Comp(int i) { static const char* c[] = { "x", "y", "z", "w" }; return c[i & 3]; }

    // Name of a register as a float4 (or int4/bool4) lvalue or value.
    std::string RegName(const detail::Param& p, int offset, bool write)
    {
        using namespace detail;
        int n = p.num() + offset;
        char b[96];
        switch (p.type())
        {
        case R_TEMP: snprintf(b, sizeof b, "r%d", n); return b;
        case R_INPUT:
            if (m_pixel)
            {
                if (m_major < 3) { snprintf(b, sizeof b, "vc%d", n); return b; }   // colours
                if (p.hasRel) { snprintf(b, sizeof b, "vin[%s + %d]", RelIndex(p).c_str(), n); return b; }
            }
            snprintf(b, sizeof b, "v%d", n); return b;
        case R_CONST:
            if (p.hasRel) { m_constF = m_pixel ? 224 : 256; snprintf(b, sizeof b, "c[%s + %d]", RelIndex(p).c_str(), n); return b; }
            if (n < 256 && m_defF[n]) { snprintf(b, sizeof b, "cd%d", n); return b; }
            if (n + 1 > m_constF) m_constF = n + 1;
            snprintf(b, sizeof b, "c[%d]", n); return b;
        case 3:
            if (m_pixel) { snprintf(b, sizeof b, "t%d", n); return b; }
            return "a0";
        case R_RASTOUT: return n == 0 ? "oPos" : n == 1 ? "oFog" : "oPts";
        case R_ATTROUT: snprintf(b, sizeof b, "oD%d", n); return b;
        case R_OUTPUT:
            if (m_major >= 3) { snprintf(b, sizeof b, "o%d", n); return b; }
            snprintf(b, sizeof b, "oT%d", n); return b;
        case R_CONSTINT:
            if (n < 16 && m_defI[n]) { snprintf(b, sizeof b, "cid%d", n); return b; }
            m_constIB = true;
            snprintf(b, sizeof b, "ci[%d]", n); return b;
        case R_COLOROUT: snprintf(b, sizeof b, "oC%d", n); return b;
        case R_DEPTHOUT: return "oDepth";
        case R_LOOP: return "aL";
        case R_MISCTYPE: return n == 0 ? "vPos" : "vFace";
        case R_PREDICATE: return "p0";
        default: (void)write; snprintf(b, sizeof b, "unknown_reg_%d_%d", p.type(), n); return b;
        }
    }

    std::string RelIndex(const detail::Param& p)
    {
        detail::Param r; r.tok = p.rel;
        if (r.type() == detail::R_LOOP) return "aL";
        return std::string("a0.") + Comp(int((p.rel >> 16) & 3));
    }

    static std::string Swz(uint32_t s)
    {
        if (s == 0xE4) return "";
        std::string r = ".";
        for (int i = 0; i < 4; i++) r += Comp(int((s >> (2 * i)) & 3));
        return r;
    }

    // Source operand as a float4 expression (swizzle, then modifier).
    std::string Src(const detail::Param& p, int offset = 0)
    {
        using namespace detail;
        std::string e = RegName(p, offset, false);
        int ty = p.type();
        if (ty == R_CONSTINT || ty == 3 && !m_pixel || ty == R_LOOP) e = "float4(" + e + ")";
        if (ty == R_MISCTYPE && p.num() == 1) e = "vFace.xxxx";
        else if (ty == R_DEPTHOUT || ty == R_RASTOUT && p.num() != 0) e = "(" + e + ").xxxx";
        else e += Swz(p.swz());
        switch (p.smod())
        {
        case 1: return "(-" + e + ")";
        case 2: return "(" + e + " - 0.5)";
        case 3: return "(0.5 - " + e + ")";
        case 4: return "(2.0 * " + e + " - 1.0)";
        case 5: return "(1.0 - 2.0 * " + e + ")";
        case 6: return "(1.0 - " + e + ")";
        case 7: return "(2.0 * " + e + ")";
        case 8: return "(-2.0 * " + e + ")";
        case 9: return "(" + e + " / " + e + ".z)";
        case 10: return "(" + e + " / " + e + ".w)";
        case 11: return "abs(" + e + ")";
        case 12: return "(-abs(" + e + "))";
        default: return e;
        }
    }
    // Scalar source: the first component the swizzle selects.
    std::string SrcS(const detail::Param& p)
    {
        detail::Param q = p;
        uint32_t c = p.swz() & 3;
        q.tok = (p.tok & ~0x00FF0000u) | ((c * 0x55u) << 16);
        return "(" + Src(q) + ").x";
    }
    std::string Bool(const detail::Param& p)
    {
        using namespace detail;
        int n = p.num();
        if (p.type() == R_CONSTBOOL)
        {
            if (n < 16 && m_defB[n]) return "cbd" + std::to_string(n);
            m_constIB = true;
            return "((cb >> " + std::to_string(n) + ") & 1)";
        }
        if (p.type() == R_PREDICATE)
        {
            std::string e = "p0." + std::string(Comp(int(p.swz() & 3)));
            return p.smod() == 13 ? "!" + e : e;
        }
        return "false";
    }

    std::string MaskStr(uint32_t m)
    {
        if (m == 0xF || m == 0) return "";
        std::string s = ".";
        for (int i = 0; i < 4; i++) if (m & (1u << i)) s += Comp(i);
        return s;
    }

    // dst = value (a float4 expression), with write mask, saturate and predicate.
    void Write(const detail::Param& d, const std::string& v, const std::string& pred = {})
    {
        using namespace detail;
        int ty = d.type();
        std::string name = RegName(d, 0, true);
        std::string val = d.sat() ? "saturate(" + v + ")" : v;
        bool scalar = ty == R_DEPTHOUT || ty == R_RASTOUT && d.num() != 0;
        if (scalar)
        {
            if (pred.empty()) Line(name + " = (" + val + ").x;");
            else Line(name + " = " + pred + ".x ? (" + val + ").x : " + name + ";");
            return;
        }
        if (ty == 3 && !m_pixel)   // a0: mova rounds to nearest
        {
            std::string m = MaskStr(d.mask());
            Line("a0" + m + " = int4(round(" + val + "))" + m + ";");
            return;
        }
        if (ty == R_PREDICATE)
        {
            std::string m = MaskStr(d.mask());
            Line("p0" + m + " = (" + val + ")" + m + ";");
            return;
        }
        std::string m = MaskStr(d.mask());
        if (pred.empty()) Line(name + m + " = (" + val + ")" + m + ";");
        else Line(name + m + " = " + pred + m + " ? (" + val + ")" + m + " : " + name + m + ";");
    }

    static std::string Cmp(uint32_t c, const std::string& a, const std::string& b)
    {
        static const char* ops[] = { "false", ">", "==", ">=", "<", "!=", "<=", "true" };
        c &= 7;
        if (c == 0) return "false";
        if (c == 7) return "true";
        return "(" + a + " " + ops[c] + " " + b + ")";
    }

    void OpenSub(int label)
    {
        if (m_inSub) CloseSub();
        m_inSub = true;
        m_body = &m_subs;
        m_depth = 1;
        m_protos += "void sub" + std::to_string(label) + "();\n";
        m_subs += "void sub" + std::to_string(label) + "()\n{\n";
    }
    void CloseSub()
    {
        m_subs += "}\n";
        m_inSub = false;
    }

    bool Emit(uint32_t t, const uint32_t* a, uint32_t len, std::string& err)
    {
        using namespace detail;
        uint32_t op = t & 0xFFFF, ctl = (t >> 16) & 0xFF;
        bool predicated = (t >> 28) & 1;
        const uint32_t* e = a + len;
        const uint32_t* q = a;
        auto rd = [&](bool src) { return Read(q, e, src); };
        switch (op)
        {
        case NOP: case DCL: case DEF: case DEFI: case DEFB: case PHASE: return true;
        default: break;
        }
        // flow control
        switch (op)
        {
        case IF: { Param s = rd(true); Line("if (" + Bool(s) + ")"); Line("{"); m_depth++; return true; }
        case IFC: { Param s0 = rd(true), s1 = rd(true); Line("if " + Cmp(ctl, SrcS(s0), SrcS(s1))); Line("{"); m_depth++; return true; }
        case ELSE: m_depth--; Line("}"); Line("else"); Line("{"); m_depth++; return true;
        case ENDIF: case ENDREP: m_depth--; Line("}"); return true;
        case ENDLOOP:
            if (m_loopStep.empty()) { err = "endloop without loop"; return false; }
            Line("aL += " + m_loopStep.back() + ".z;");
            m_loopStep.pop_back();
            m_depth--; Line("}");
            Line("aL = aLsave" + std::to_string(m_depth - 1) + ";");
            m_depth--; Line("}");
            return true;
        case BREAK: Line("break;"); return true;
        case BREAKC: { Param s0 = rd(true), s1 = rd(true); Line("if " + Cmp(ctl, SrcS(s0), SrcS(s1)) + " break;"); return true; }
        case BREAKP: { Param s = rd(true); Line("if (" + Bool(s) + ") break;"); return true; }
        case REP:
        {
            Param s = rd(true);
            std::string n = RegName(s, 0, false), k = "rep" + std::to_string(m_loops++);
            Line("[loop] for (int " + k + " = 0; " + k + " < " + n + ".x; " + k + "++)");
            Line("{"); m_depth++;
            return true;
        }
        case LOOP_:
        {
            rd(true);                     // aL
            Param s = rd(true);           // i#
            std::string n = RegName(s, 0, false), k = "loop" + std::to_string(m_loops++);
            Line("{"); m_depth++;
            Line("int aLsave" + std::to_string(m_depth - 1) + " = aL;");
            Line("aL = " + n + ".y;");
            Line("[loop] for (int " + k + " = 0; " + k + " < " + n + ".x; " + k + "++)");
            m_loopStep.push_back(n);
            Line("{"); m_depth++;
            return true;
        }
        case LABEL_: { Param l = rd(true); OpenSub(l.num()); return true; }
        case RET:
            if (m_inSub && m_depth == 1) { CloseSub(); m_body = &m_main; return true; }
            Line("return;");
            return true;
        case CALL: { Param l = rd(true); Line("sub" + std::to_string(l.num()) + "();"); return true; }
        case CALLNZ: { Param l = rd(true), b = rd(true); Line("if (" + Bool(b) + ") sub" + std::to_string(l.num()) + "();"); return true; }
        case TEXKILL:
        {
            Param d = rd(false);
            std::string r = RegName(d, 0, false);
            Line("if (any(" + r + (m_major >= 2 ? "" : ".xyz") + " < 0.0)) discard;");
            return true;
        }
        default: break;
        }
        Param d = rd(false);
        std::string pred;
        if (predicated)
        {
            Param p = rd(true);
            std::string sw = Swz(p.swz());
            pred = std::string(p.smod() == 13 ? "!" : "") + "p0" + (sw.empty() ? ".xyzw" : sw);
        }
        std::vector<Param> s;
        while (q < e) s.push_back(rd(true));
        auto S = [&](size_t i) { return i < s.size() ? Src(s[i]) : std::string("float4(0, 0, 0, 0)"); };
        auto SS = [&](size_t i) { return i < s.size() ? SrcS(s[i]) : std::string("0.0"); };
        auto need = [&](size_t n) { if (s.size() < n) { err = "instruction " + std::to_string(op) + " has too few operands"; return false; } return true; };
        switch (op)
        {
        case MOV: if (!need(1)) return false; Write(d, S(0), pred); return true;
        case MOVA: if (!need(1)) return false; Write(d, S(0), pred); return true;
        case ADD: if (!need(2)) return false; Write(d, "(" + S(0) + " + " + S(1) + ")", pred); return true;
        case SUB: if (!need(2)) return false; Write(d, "(" + S(0) + " - " + S(1) + ")", pred); return true;
        case MUL: if (!need(2)) return false; Write(d, "d9mul(" + S(0) + ", " + S(1) + ")", pred); return true;
        case MAD: if (!need(3)) return false; Write(d, "(d9mul(" + S(0) + ", " + S(1) + ") + " + S(2) + ")", pred); return true;
        case RCP: m_inf = true; if (!need(1)) return false; Write(d, "d9rcp(" + SS(0) + ").xxxx", pred); return true;
        case RSQ: m_inf = true; if (!need(1)) return false; Write(d, "d9rsq(" + SS(0) + ").xxxx", pred); return true;
        case DP3: if (!need(2)) return false; Write(d, "d9dp3(" + S(0) + ", " + S(1) + ").xxxx", pred); return true;
        case DP4: if (!need(2)) return false; Write(d, "d9dp4(" + S(0) + ", " + S(1) + ").xxxx", pred); return true;
        case MIN: if (!need(2)) return false; Write(d, "min(" + S(0) + ", " + S(1) + ")", pred); return true;
        case MAX: if (!need(2)) return false; Write(d, "max(" + S(0) + ", " + S(1) + ")", pred); return true;
        case SLT: if (!need(2)) return false; Write(d, "d9lt(" + S(0) + ", " + S(1) + ")", pred); return true;
        case SGE: if (!need(2)) return false; Write(d, "d9ge(" + S(0) + ", " + S(1) + ")", pred); return true;
        case EXP: case EXPP: m_inf = true; if (!need(1)) return false; Write(d, "d9exp(" + SS(0) + ").xxxx", pred); return true;
        case LOG: case LOGP: m_inf = true; if (!need(1)) return false; Write(d, "d9log(" + SS(0) + ").xxxx", pred); return true;
        case LIT: if (!need(1)) return false; Write(d, "d9lit(" + S(0) + ")", pred); return true;
        case DST: if (!need(2)) return false; Write(d, "float4(1.0, (" + S(0) + ").y * (" + S(1) + ").y, (" + S(0) + ").z, (" + S(1) + ").w)", pred); return true;
        case LRP: if (!need(3)) return false; Write(d, "(d9mul(" + S(0) + ", " + S(1) + " - " + S(2) + ") + " + S(2) + ")", pred); return true;
        case FRC: if (!need(1)) return false; Write(d, "frac(" + S(0) + ")", pred); return true;
        case POW: m_inf = true; if (!need(2)) return false; Write(d, "d9pow(" + SS(0) + ", " + SS(1) + ").xxxx", pred); return true;
        case CRS: if (!need(2)) return false; Write(d, "float4(cross((" + S(0) + ").xyz, (" + S(1) + ").xyz), 0.0)", pred); return true;
        case SGN: if (!need(1)) return false; Write(d, "sign(" + S(0) + ")", pred); return true;
        case ABS: if (!need(1)) return false; Write(d, "abs(" + S(0) + ")", pred); return true;
        case NRM: m_inf = true; if (!need(1)) return false; Write(d, "d9nrm(" + S(0) + ")", pred); return true;
        case SINCOS: if (!need(1)) return false; Write(d, "float4(cos(" + SS(0) + "), sin(" + SS(0) + "), 0.0, 0.0)", pred); return true;
        case DP2ADD: if (!need(3)) return false; Write(d, "(d9dp2(" + S(0) + ", " + S(1) + ") + " + SS(2) + ").xxxx", pred); return true;
        case CMP: if (!need(3)) return false; Write(d, "d9cmp(" + S(0) + ", " + S(1) + ", " + S(2) + ")", pred); return true;
        case DSX: if (!need(1)) return false; Write(d, "ddx(" + S(0) + ")", pred); return true;
        case DSY: if (!need(1)) return false; Write(d, "ddy(" + S(0) + ")", pred); return true;
        case SETP: if (!need(2)) return false; Write(d, Cmp(ctl, S(0), S(1)), {}); return true;
        case M4x4: case M4x3: case M3x4: case M3x3: case M3x2:
        {
            if (!need(2)) return false;
            int rows = op == M4x4 || op == M3x4 ? 4 : op == M4x3 || op == M3x3 ? 3 : 2;
            bool four = op == M4x4 || op == M4x3;
            std::string v = "float4(";
            for (int i = 0; i < 4; i++)
            {
                if (i) v += ", ";
                if (i >= rows) { v += "0.0"; continue; }
                std::string row = Src(s[1], i);
                v += four ? "d9dp4(" + S(0) + ", " + row + ")" : "d9dp3(" + S(0) + ", " + row + ")";
            }
            Write(d, v + ")", pred);
            return true;
        }
        case TEX: case TEXLDL: case TEXLDD:
        {
            if (!need(2)) return false;
            int sn = s[1].num() & 15;
            int ty = m_samplerType[sn] ? m_samplerType[sn] : 2;
            std::string uv = "(" + S(0) + ")";
            std::string c = ty == 2 ? uv + ".xy" : uv + ".xyz";
            std::string tex = (m_pixel ? "tex" : "vtex") + std::to_string(sn), smp = (m_pixel ? "smp" : "vsmp") + std::to_string(sn);
            std::string v;
            if (m_pixel && (m_o.shadowMask >> sn & 1))
            {
                std::string w = ctl == 1 ? uv + ".w" : "1.0";
                const std::string z = (m_o.reversedZ ? "(1.0 - " + uv + ".z / " + w + ")" : uv + ".z / " + w);
                if (m_o.softShadows) v = "d9shadow(tex" + std::to_string(sn) + ", cmp" + std::to_string(sn) + ", " + uv + ".xy / " + w + ", " + z + ").xxxx";
                else v = tex + ".SampleCmpLevelZero(cmp" + std::to_string(sn) + ", " + uv + ".xy / " + w + ", " + z + ").xxxx";
            }
            else if (op == TEXLDL || !m_pixel) v = tex + ".SampleLevel(" + smp + ", " + c + ", " + uv + ".w)";
            else if (op == TEXLDD) { if (!need(4)) return false; std::string g = ty == 2 ? ".xy" : ".xyz"; v = tex + ".SampleGrad(" + smp + ", " + c + ", (" + S(2) + ")" + g + ", (" + S(3) + ")" + g + ")"; }
            else if (ctl == 1) v = tex + ".Sample(" + smp + ", " + c + " / " + uv + ".w)";
            else if (ctl == 2) v = tex + ".SampleBias(" + smp + ", " + c + ", clamp(" + uv + ".w, -16.0, 15.99))";
            else v = tex + ".Sample(" + smp + ", " + c + ")";
            v = "(" + v + ")" + Swz(s[1].swz());
            Write(d, v, pred);
            return true;
        }
        default:
            err = "opcode " + std::to_string(op) + " not supported";
            return false;
        }
    }

    // Link slot of a vs3 output / ps3 input declaration.
    static std::string Slot(int usage, int index)
    {
        switch (usage)
        {
        case 5: return "t" + std::to_string(index & 15);           // TEXCOORD
        case 10: return "c" + std::to_string(index & 1);           // COLOR
        case 11: return "fog";                                      // FOG
        case 3: return "t" + std::to_string(10 + (index & 1));     // NORMAL
        case 6: return "t12";                                       // TANGENT
        case 7: return "t13";                                       // BINORMAL
        case 1: return "t14";                                       // BLENDWEIGHT
        case 4: return "t15";                                       // PSIZE
        case 0: return index ? "t15" : "pos";                       // POSITION
        default: return "t15";
        }
    }

    void Assemble(std::string& out)
    {
        std::string& o = out;
        o += m_pixel ? "// translated from ps_" : "// translated from vs_";
        o += std::to_string(m_major) + "_" + std::to_string(m_minor) + "\n";
        if (m_pixel) o += "cbuffer D9Ps : register(b1) { int4 ci[16]; uint cb; float4 c[224]; }\n";
        else o += "cbuffer D9Vs : register(b0) { int4 ci[16]; uint cb; float4 c[256]; }\n";
        o += "cbuffer D9Fixed : register(b2) { float4 dx_halfpixel; float4 dx_alpharef; float4 dx_fog; float4 dx_fogcolor; float4 dx_clip[6]; }\n";
        // The vertex position is "precise": d9mul has two forms (below), and without it the compiler
        // fuses the plain one's multiply and add into one rounding. Two shaders with the same
        // position instructions then gave a vertex two depths, and their passes z-fought.
        o += std::string("struct D9Link\n{\n    ") + (m_pixel ? "" : "precise ") + "float4 pos : SV_Position;\n";
        for (int i = 0; i < 16; i++) o += "    " + std::string(Centroid("t" + std::to_string(i)) ? "centroid " : "") + "float4 t" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
        o += "    " + std::string(Centroid("c0") ? "centroid " : "") + "float4 c0 : COLOR0;\n";
        o += "    " + std::string(Centroid("c1") ? "centroid " : "") + "float4 c1 : COLOR1;\n";
        o += "    float4 fog : FOG0;\n";
        if (!m_pixel && m_o.clipMask)
        {
            o += "    float4 clip0 : SV_ClipDistance0;\n";
            if (m_o.clipMask & 0x30) o += "    float2 clip1 : SV_ClipDistance1;\n";
        }
        o += "};\n";
        o += "float4 d9lit(float4 s) { float4 r = float4(1.0, 0.0, 0.0, 1.0); if (s.x > 0.0) { r.y = s.x; if (s.y > 0.0) r.z = pow(s.y, clamp(s.w, -127.9961, 127.9961)); } return r; }\n";
        // D3D9 float rules, measured on the hardware with shadereq --semantics:
        //   a multiply with a 0 factor gives 0, even against inf or NaN (SM5 gives NaN);
        //   pow is exp(y * log|x|) with that multiply, so pow(0, 0) = 1 and pow(NaN, y) = NaN;
        //   cmp/sge/slt with a NaN take the "false" side.
        // Infinities and NaN only come from rcp, rsq, log, exp, pow and nrm (and from inputs),
        // so only shaders with one of those pay for the exact forms; others use plain maths.
        o += "float d9rcp(float x) { return 1.0 / x; }\n";
        o += "float d9rsq(float x) { return rsqrt(abs(x)); }\n";
        o += "float d9log(float x) { return log2(abs(x)); }\n";
        o += "float d9exp(float x) { return exp2(x); }\n";
        if (m_inf)
        {
            // NaN tests on the bits: the compiler folds x == x, and may swap a >= into a <.
            o += "bool4 d9num(float4 x) { return (asuint(x) & 0x7fffffff) <= 0x7f800000; }\n";
            o += "float4 d9mul(float4 a, float4 b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }\n";
            o += "float4 d9ge(float4 a, float4 b) { return (a >= b && d9num(a) && d9num(b)) ? 1.0 : 0.0; }\n";
            o += "float4 d9lt(float4 a, float4 b) { return (a < b && d9num(a) && d9num(b)) ? 1.0 : 0.0; }\n";
            o += "float4 d9cmp(float4 c, float4 a, float4 b) { return (c >= 0.0 && d9num(c)) ? a : b; }\n";
        }
        else
        {
            o += "float4 d9mul(float4 a, float4 b) { return a * b; }\n";
            o += "float4 d9ge(float4 a, float4 b) { return a >= b ? 1.0 : 0.0; }\n";
            o += "float4 d9lt(float4 a, float4 b) { return a < b ? 1.0 : 0.0; }\n";
            o += "float4 d9cmp(float4 c, float4 a, float4 b) { return c >= 0.0 ? a : b; }\n";
        }
        o += "float d9pow(float x, float y) { return exp2(d9mul(y.xxxx, log2(abs(x)).xxxx).x); }\n";
        o += "float d9dp2(float4 a, float4 b) { float4 m = d9mul(a, b); return m.x + m.y; }\n";
        o += "float d9dp3(float4 a, float4 b) { float4 m = d9mul(a, b); return m.x + m.y + m.z; }\n";
        o += "float d9dp4(float4 a, float4 b) { float4 m = d9mul(a, b); return m.x + m.y + m.z + m.w; }\n";
        o += "float4 d9nrm(float4 v) { return d9mul(v, rsqrt(d9dp3(v, v)).xxxx); }\n";
        // samplers
        for (int i = 0; i < 16; i++)
        {
            if (!(m_samplerUsed >> i & 1)) continue;
            int ty = m_samplerType[i] ? m_samplerType[i] : 2;
            const char* tt = ty == 3 ? "TextureCube" : ty == 4 ? "Texture3D" : "Texture2D";
            std::string n = std::to_string(i);
            if (m_pixel)
            {
                o += std::string(tt) + " tex" + n + " : register(t" + n + ");\n";
                if (m_o.shadowMask >> i & 1) o += "SamplerComparisonState cmp" + n + " : register(s" + n + ");\n";
                else o += "SamplerState smp" + n + " : register(s" + n + ");\n";
            }
            else
            {
                std::string r = std::to_string(i);   // D3DVERTEXTEXTURESAMPLER0-3: the vertex stage's own slots
                o += std::string(tt) + " vtex" + n + " : register(t" + r + ");\n";
                o += "SamplerState vsmp" + n + " : register(s" + r + ");\n";
            }
        }
        o += m_defs;
        // registers
        for (int i = 0; i < 32; i++) if (m_temps >> i & 1) o += "static float4 r" + std::to_string(i) + " = float4(0, 0, 0, 0);\n";
        for (int i = 0; i < 64; i++) if (m_tempsHi >> i & 1) o += "static float4 r" + std::to_string(32 + i) + " = float4(0, 0, 0, 0);\n";
        o += "static int4 a0 = int4(0, 0, 0, 0);\nstatic int aL = 0;\nstatic bool4 p0 = bool4(false, false, false, false);\n";
        if (m_pixel)
        {
            for (int i = 0; i < 16; i++) if (m_tin >> i & 1) o += "static float4 t" + std::to_string(i) + ";\n";
            if (m_major < 3) { for (int i = 0; i < 2; i++) o += "static float4 vc" + std::to_string(i) + ";\n"; }
            else { for (int i = 0; i < 32; i++) if (m_in[i].usage >= 0 || (m_cin >> i & 1)) o += "static float4 v" + std::to_string(i) + " = float4(0, 0, 0, 0);\n"; }
            o += "static float4 vin[12];\n";
            o += "static float4 vPos = float4(0, 0, 0, 0);\nstatic float vFace = 1.0;\n";
            for (int i = 0; i < 4; i++) o += "static float4 oC" + std::to_string(i) + " = float4(0, 0, 0, 0);\n";
            o += "static float oDepth = 0.0;\n";
        }
        else
        {
            for (int i = 0; i < 32; i++) if (m_in[i].usage >= 0 || (m_vin >> i & 1)) o += "static float4 v" + std::to_string(i) + " = float4(0, 0, 0, 0);\n";
            o += "static float4 oPos = float4(0, 0, 0, 0);\nstatic float oFog = 0.0, oPts = 0.0;\n";
            for (int i = 0; i < 2; i++) o += "static float4 oD" + std::to_string(i) + " = float4(0, 0, 0, 0);\n";
            for (int i = 0; i < 16; i++) o += "static float4 oT" + std::to_string(i) + " = float4(0, 0, 0, 0);\n";
            for (int i = 0; i < 16; i++) o += "static float4 o" + std::to_string(i) + " = float4(0, 0, 0, 0);\n";
        }
        if (m_pixel && m_o.softShadows && m_o.shadowMask) o += SoftShadowHlsl();
        o += m_protos;
        o += m_subs;
        o += "void d9main()\n{\n" + m_main + "}\n";
        if (m_pixel) AssemblePs(o); else AssembleVs(o);
    }

    bool Centroid(const std::string& slot) const
    {
        if (!m_pixel) return false;
        if (m_major >= 3)
        {
            for (int i = 0; i < 32; i++) if (m_in[i].usage >= 0 && m_in[i].centroid && Slot(m_in[i].usage, m_in[i].index) == slot) return true;
            return false;
        }
        return false;
    }

    void AssembleVs(std::string& o)
    {
        o += "struct D9In\n{\n";
        for (auto& in : m_inputs)
        {
            bool u = m_o.uintInputs >> in.reg & 1, si = m_o.sintInputs >> in.reg & 1;
            o += std::string("    ") + (si ? "int4" : u ? "uint4" : "float4") + " v" + std::to_string(in.reg) + " : " + detail::Usage[in.usage < 14 ? in.usage : 5] + std::to_string(in.index) + ";\n";
        }
        if (m_inputs.empty()) o += "    uint vid : SV_VertexID;\n";
        o += "};\nD9Link main(D9In i)\n{\n";
        for (auto& in : m_inputs) o += "    v" + std::to_string(in.reg) + " = float4(i.v" + std::to_string(in.reg) + ");\n";
        o += "    d9main();\n    D9Link o = (D9Link)0;\n";
        if (m_major >= 3)
        {
            for (int i = 0; i < 16; i++)
            {
                if (m_out[i].usage < 0) continue;
                std::string slot = Slot(m_out[i].usage, m_out[i].index);
                if (slot == "pos") o += "    oPos = o" + std::to_string(i) + ";\n";
                else if (slot == "fog") o += "    o.fog = o" + std::to_string(i) + ";\n";
                else o += "    o." + slot + " = o" + std::to_string(i) + ";\n";
            }
        }
        else
        {
            for (int i = 0; i < 8; i++) o += "    o.t" + std::to_string(i) + " = oT" + std::to_string(i) + ";\n";
            o += "    o.c0 = saturate(oD0);\n    o.c1 = saturate(oD1);\n    o.fog = oFog.xxxx;\n";
        }
        if (m_o.clipMask)
        {
            o += "    float cd[6];\n";
            for (int i = 0; i < 6; i++) o += "    cd[" + std::to_string(i) + "] = " + ((m_o.clipMask >> i & 1) ? "dot(oPos, dx_clip[" + std::to_string(i) + "])" : std::string("1.0")) + ";\n";
            o += "    o.clip0 = float4(cd[0], cd[1], cd[2], cd[3]);\n";
            if (m_o.clipMask & 0x30) o += "    o.clip1 = float2(cd[4], cd[5]);\n";
        }
        o += "    o.pos = oPos;\n    o.pos.xy += dx_halfpixel.xy * oPos.w;\n    return o;\n}\n";
    }

    void AssemblePs(std::string& o)
    {
        o += "struct D9Out\n{\n";
        uint32_t cols = m_colorOut | 1;
        for (int i = 0; i < 4; i++) if (cols >> i & 1) o += "    float4 oC" + std::to_string(i) + " : SV_Target" + std::to_string(i) + ";\n";
        if (m_depthOut) o += "    float oDepth : SV_Depth;\n";
        o += "};\nD9Out main(D9Link i";
        if (m_vFace) o += ", bool face : SV_IsFrontFace";
        o += ")\n{\n";
        if (m_major < 3)
        {
            for (int k = 0; k < 16; k++) if (m_tin >> k & 1) o += "    t" + std::to_string(k) + " = i.t" + std::to_string(k) + ";\n";
            o += "    vc0 = saturate(i.c0);\n    vc1 = saturate(i.c1);\n";
        }
        else
        {
            for (int k = 0; k < 32; k++)
            {
                if (m_in[k].usage < 0) continue;
                std::string slot = Slot(m_in[k].usage, m_in[k].index);
                o += "    v" + std::to_string(k) + " = i." + slot + ";\n";
                if (k < 12) o += "    vin[" + std::to_string(k) + "] = v" + std::to_string(k) + ";\n";
            }
        }
        o += "    vPos = float4(i.pos.xy - 0.5, 0.0, 0.0);\n";
        if (m_vFace) o += "    vFace = face ? 1.0 : -1.0;\n";
        o += "    d9main();\n";
        uint32_t af = m_o.alphaFunc;
        if (af == 1) o += "    discard;\n";
        else if (af >= 2 && af <= 7)
        {
            static const char* ops[] = { "", "", "<", "==", "<=", ">", "!=", ">=" };
            o += std::string("    if (!(oC0.a ") + ops[af] + " dx_alpharef.x)) discard;\n";
        }
        if (m_major < 3 && m_o.fog != Fog_None)
        {
            if (m_o.fog == Fog_Vertex) o += "    float f = saturate(i.fog.x);\n";
            else if (m_o.fog == Fog_Linear) o += "    float f = saturate((dx_fog.y - i.pos.w) / (dx_fog.y - dx_fog.x));\n";
            else if (m_o.fog == Fog_Exp) o += "    float f = saturate(exp2(-1.442695 * dx_fog.z * i.pos.w));\n";
            else o += "    float f = saturate(exp2(-1.442695 * (dx_fog.z * i.pos.w) * (dx_fog.z * i.pos.w)));\n";
            o += "    oC0.rgb = lerp(dx_fogcolor.rgb, oC0.rgb, f);\n";
        }
        o += "    D9Out o;\n";
        for (int k = 0; k < 4; k++) if (cols >> k & 1) o += "    o.oC" + std::to_string(k) + " = oC" + std::to_string(k) + ";\n";
        if (m_depthOut) o += m_o.reversedZ ? "    o.oDepth = 1.0 - oDepth;\n" : "    o.oDepth = oDepth;\n";
        o += "    return o;\n}\n";
    }
};

inline bool Translate(const uint32_t* code, size_t dwords, const Options& o, std::string& hlsl, Info& info, std::string& err)
{
    Translator t(code, dwords, o);
    return t.Run(hlsl, info, err);
}
}
