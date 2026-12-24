// Dynamic state of the D3D12 shader API, part 1: matrix stacks, shader constants and the
// standard vertex shader constants the API itself keeps up to date (transforms, camera, fog).
// Semantics follow the reference CShaderAPIDx8 (shaderapidx8.cpp): D3DX conventions (row
// vectors, M = A * B applies A first), "local" stack operations multiply on the left.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace sa12
{
// ---------------------------------------------------------------- 4x4 math (D3DX conventions)

struct M4
{
    float m[4][4];
    static M4 Identity() { M4 r{}; r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1; return r; }
    float* F() { return &m[0][0]; }
    const float* F() const { return &m[0][0]; }
};

inline M4 Mul(const M4& a, const M4& b)
{
    M4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + a.m[i][3] * b.m[3][j];
    return r;
}
inline M4 Transpose(const M4& a)
{
    M4 r;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) r.m[i][j] = a.m[j][i];
    return r;
}
inline bool Inverse(const M4& a, M4& out)
{
    const float* m = a.F();
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (det == 0) return false;
    det = 1.0f / det;
    for (int i = 0; i < 16; i++) out.F()[i] = inv[i] * det;
    return true;
}
inline M4 Translation(float x, float y, float z) { M4 r = M4::Identity(); r.m[3][0] = x; r.m[3][1] = y; r.m[3][2] = z; return r; }
inline M4 Scaling(float x, float y, float z) { M4 r = M4::Identity(); r.m[0][0] = x; r.m[1][1] = y; r.m[2][2] = z; return r; }
inline M4 RotationAxis(float x, float y, float z, float angle)
{
    float l = std::sqrt(x * x + y * y + z * z);
    if (l > 0) { x /= l; y /= l; z /= l; }
    float c = std::cos(angle), s = std::sin(angle), t = 1 - c;
    M4 r = M4::Identity();
    r.m[0][0] = t * x * x + c;     r.m[0][1] = t * x * y + s * z; r.m[0][2] = t * x * z - s * y;
    r.m[1][0] = t * x * y - s * z; r.m[1][1] = t * y * y + c;     r.m[1][2] = t * y * z + s * x;
    r.m[2][0] = t * x * z + s * y; r.m[2][1] = t * y * z - s * x; r.m[2][2] = t * z * z + c;
    return r;
}
inline M4 OrthoOffCenterRH(float l, float r, float b, float t, float zn, float zf)
{
    M4 m = M4::Identity();
    m.m[0][0] = 2 / (r - l); m.m[1][1] = 2 / (t - b); m.m[2][2] = 1 / (zn - zf);
    m.m[3][0] = (l + r) / (l - r); m.m[3][1] = (t + b) / (b - t); m.m[3][2] = zn / (zn - zf);
    return m;
}
inline M4 PerspectiveRH(float w, float h, float zn, float zf)
{
    M4 m{};
    m.m[0][0] = 2 * zn / w; m.m[1][1] = 2 * zn / h; m.m[2][2] = zf / (zn - zf); m.m[2][3] = -1; m.m[3][2] = zn * zf / (zn - zf);
    return m;
}
inline M4 PerspectiveOffCenterRH(float l, float r, float b, float t, float zn, float zf)
{
    M4 m{};
    m.m[0][0] = 2 * zn / (r - l); m.m[1][1] = 2 * zn / (t - b);
    m.m[2][0] = (l + r) / (r - l); m.m[2][1] = (t + b) / (t - b); m.m[2][2] = zf / (zn - zf); m.m[2][3] = -1;
    m.m[3][2] = zn * zf / (zn - zf);
    return m;
}

// ---------------------------------------------------------------- constants

// Shader constant registers as D3D9 had them; the draw uploads what the shaders read. Each
// stage keeps the range of float registers written with new values since its last commit
// (lo..hi, empty when lo >= hi) and whether an integer or bool register changed; a write of
// the values a register already holds changes nothing (the draw path, draw.h, reuses the
// stage's last constant buffer while the registers its shader reads are unchanged).
struct Constants
{
    static constexpr int VsFloat = 256, PsFloat = 224;
    float vs[VsFloat][4] = {}, ps[PsFloat][4] = {};
    int vsInt[16][4] = {}, psInt[16][4] = {};
    uint32_t vsBool = 0, psBool = 0;
    int vsLo = 0, vsHi = VsFloat, psLo = 0, psHi = PsFloat;
    bool vsIntDirty = true, psIntDirty = true;

    static void Mark(int& lo, int& hi, int first, int end)
    {
        if (first < lo) lo = first;
        if (end > hi) hi = end;
    }
    void AllDirty() { vsLo = 0; vsHi = VsFloat; psLo = 0; psHi = PsFloat; vsIntDirty = psIntDirty = true; }
    static void SetFloats(float (*dst)[4], int count, int first, const float* v, int n, int& lo, int& hi)
    {
        if (first < 0 || !v) return;
        if (first + n > count) n = count - first;
        if (n <= 0) return;
        if (!memcmp(dst[first], v, size_t(n) * 16)) return;
        memcpy(dst[first], v, size_t(n) * 16);
        Mark(lo, hi, first, first + n);
    }
    void SetVs(int first, const float* v, int n) { SetFloats(vs, VsFloat, first, v, n, vsLo, vsHi); }
    void SetPs(int first, const float* v, int n) { SetFloats(ps, PsFloat, first, v, n, psLo, psHi); }
    static void SetInts(int (*dst)[4], int first, const int* v, int n, bool& dirty)
    {
        if (first < 0 || !v) return;
        if (first + n > 16) n = 16 - first;
        if (n <= 0) return;
        // they are loop counts, steps and starts; a count is 0 to 255 in Direct3D 9, and an
        // unlimited one would stop the graphics card
        int lim[16][4];
        memcpy(lim, v, size_t(n) * 16);
        for (int i = 0; i < n; i++) lim[i][0] = lim[i][0] < 0 ? 0 : lim[i][0] > 255 ? 255 : lim[i][0];
        if (!memcmp(dst[first], lim, size_t(n) * 16)) return;
        memcpy(dst[first], lim, size_t(n) * 16);
        dirty = true;
    }
    static void SetBools(uint32_t& bits, int first, const int* v, int n, bool& dirty)
    {
        uint32_t was = bits;
        for (int i = 0; i < n && first + i < 16; i++)
        {
            if (first + i < 0) continue;
            uint32_t b = 1u << (first + i);
            bits = v[i] ? bits | b : bits & ~b;
        }
        if (bits != was) dirty = true;
    }
};

// Register numbers of the standard vertex shader constants (ishadersystem_declarations.h).
enum : int
{
    VsCameraPos = 2, VsModelViewProj = 4, VsViewProj = 8, VsModelViewProjRow3 = 12, VsViewProjRow3 = 13,
    VsFogParams = 16, VsModel = 58,
};

// ---------------------------------------------------------------- transforms

class Transforms
{
public:
    static constexpr int Modes = 11;     // MATERIAL_VIEW .. MATERIAL_MODEL
    static constexpr int Model = 10, View = 0, Projection = 1;
    std::vector<M4> stack[Modes];
    int mode = 0;
    bool changed[Modes] = {};
    bool fastClip = false, fastClipDirty = false;
    float fastClipPlane[4] = {};
    M4 fastClipProjection = M4::Identity();
    float camera[4] = { 0, 0, 0.01f, 1 };
    int bones = 0;                       // SetNumBoneWeights
    int lastBonesSent = 0;               // matrices of the last SetSkinningMatrices, for the draw trace
    bool modelOwed = false;              // the model matrix changed and the model constants of a draw without bones are not written yet
    float boneMatrices[53][12] = {};
    int maxBoneLoaded = 0;

    Transforms() { for (auto& s : stack) s.assign(1, M4::Identity()); for (auto& c : changed) c = true; }

    M4& Top(int m) { return stack[m].back(); }
    const M4& Top(int m) const { return stack[m].back(); }
    void Changed()
    {
        changed[mode] = true;
        if (mode == View) Camera();
    }
    void Push() { stack[mode].push_back(stack[mode].back()); }
    void Pop() { if (stack[mode].size() > 1) { stack[mode].pop_back(); Changed(); } }
    void Load(const float* m) { memcpy(Top(mode).F(), m, 64); Changed(); }
    void LoadIdentity() { Top(mode) = M4::Identity(); Changed(); }
    void Mult(const M4& m) { Top(mode) = Mul(Top(mode), m); Changed(); }          // ID3DXMatrixStack::MultMatrix
    void MultLocal(const M4& m) { Top(mode) = Mul(m, Top(mode)); Changed(); }     // MultMatrixLocal
    // The matrix calls of the shader API on the current stack (IShaderDynamicAPI::Ortho and the others).
    void SetMode(int m) { mode = m >= 0 && m < Modes ? m : Model; }
    void Ortho(double left, double top, double right, double bottom, double zn, double zf)
    {
        MultLocal(OrthoOffCenterRH(float(left), float(right), float(top), float(bottom), float(zn), float(zf)));
    }
    void PerspectiveX(double fovx, double aspect, double zn, double zf)
    {
        float w = float(2 * zn * tan(fovx * 3.14159265358979323846 / 360.0)), h = w / float(aspect);
        MultLocal(PerspectiveRH(w, h, float(zn), float(zf)));
    }
    void PerspectiveOffCenterX(double fovx, double aspect, double zn, double zf, double bottom, double top, double left, double right)
    {
        float w = float(2 * zn * tan(fovx * 3.14159265358979323846 / 360.0)), h = w / float(aspect);
        float l = float(-(w / 2.0f) * (1.0f - left) + left * (w / 2.0f));
        float r = float(-(w / 2.0f) * (1.0f - right) + right * (w / 2.0f));
        float b = float(-(h / 2.0f) * (1.0f - bottom) + bottom * (h / 2.0f));
        float t = float(-(h / 2.0f) * (1.0f - top) + top * (h / 2.0f));
        MultLocal(PerspectiveOffCenterRH(l, r, b, t, float(zn), float(zf)));
    }
    void Rotate(float angle, float x, float y, float z) { MultLocal(RotationAxis(x, y, z, 3.14159265f * angle / 180.0f)); }
    void Translate(float x, float y, float z) { MultLocal(Translation(x, y, z)); }
    void Scale(float x, float y, float z) { MultLocal(Scaling(x, y, z)); }
    void LoadCameraToWorld()
    {
        M4 inv;
        if (!Inverse(Top(View), inv)) inv = M4::Identity();
        inv.m[3][0] = inv.m[3][1] = inv.m[3][2] = 0;
        Top(mode) = inv; Changed();
    }

    // The projection the game set, with the oblique near plane when fast clip is on: what the fog, the soft particle depth and
    // the shaders that read the clip depth work from.
    const M4& Projection_() const { return fastClip ? fastClipProjection : Top(Projection); }

    // gfx_reversed_z (depth.h): the projection the vertex position goes through. Clip depth z becomes w - z, so the near plane
    // lands on 1 and the far plane on 0; the game's matrices and the depth rows the shaders use (VsViewProjRow3) stay as set.
    bool reversedZ = false;
    // The temporal anti-aliasing (taa.h): a sub-pixel offset of the scene's perspective projections, in clip space
    // (2 / width per pixel to the right, -2 / height per pixel down); 0 0 when none. The game's matrices stay as set.
    float jitter[2] = { 0, 0 };
    void SetJitter(float x, float y)
    {
        if (jitter[0] == x && jitter[1] == y) return;
        jitter[0] = x; jitter[1] = y;
        changed[Projection] = true;
    }
    M4 ShaderProjection() const { return ShaderProjectionOf(Projection_()); }
    M4 ShaderProjectionOf(M4 p) const
    {
        // only perspective projections: the interface and the full-screen passes stay on the pixel grid
        if ((jitter[0] != 0 || jitter[1] != 0) && p.m[2][3] != 0)
            for (auto& row : p.m) { row[0] += jitter[0] * row[3]; row[1] += jitter[1] * row[3]; }
        if (reversedZ) for (auto& row : p.m) row[2] = row[3] - row[2];
        return p;
    }

    void Camera()
    {
        const M4& v = Top(View);
        camera[0] = -(v.m[3][0] * v.m[0][0] + v.m[3][1] * v.m[0][1] + v.m[3][2] * v.m[0][2]);
        camera[1] = -(v.m[3][0] * v.m[1][0] + v.m[3][1] * v.m[1][1] + v.m[3][2] * v.m[1][2]);
        camera[2] = -(v.m[3][0] * v.m[2][0] + v.m[3][1] * v.m[2][1] + v.m[3][2] * v.m[2][2]);
        camera[3] = 1;
        if (std::fabs(camera[2]) <= 0.00001f) camera[2] = 0.01f;
    }

    // CommitFastClipPlane: the clip plane into the projection's third column.
    void CommitFastClip(const M4& userClipTransform)
    {
        // The oblique projection is made from the view and the projection, so it follows them (called before Commit clears `changed`).
        if (!fastClip || !(fastClipDirty || changed[View] || changed[Projection])) return;
        fastClipDirty = false;
        fastClipProjection = M4::Identity();
        M4 viewToProj = Top(Projection);
        viewToProj.m[3][2] *= 0.5f;
        M4 worldToViewInv, viewToProjInv;
        if (!Inverse(userClipTransform, worldToViewInv) || !Inverse(viewToProj, viewToProjInv)) return;
        M4 a = Transpose(worldToViewInv), b = Transpose(viewToProjInv);
        float p[4] = { fastClipPlane[0], fastClipPlane[1], fastClipPlane[2], fastClipPlane[3] };
        float l = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (l > 0) for (float& x : p) x /= l;
        auto xf = [](const float* v, const M4& m, float* o)
        {
            for (int j = 0; j < 4; j++) o[j] = v[0] * m.m[0][j] + v[1] * m.m[1][j] + v[2] * m.m[2][j] + v[3] * m.m[3][j];
        };
        float c1[4], c2[4];
        xf(p, a, c1); xf(c1, b, c2);
        if (c2[2] * c2[3] <= -0.4f)
        {
            float n = std::sqrt(c2[0] * c2[0] + c2[1] * c2[1] + c2[2] * c2[2] + c2[3] * c2[3]);
            if (n > 0) for (float& x : c2) x /= n;
            fastClipProjection.m[0][2] = c2[0]; fastClipProjection.m[1][2] = c2[1];
            fastClipProjection.m[2][2] = c2[2]; fastClipProjection.m[3][2] = c2[3];
        }
        fastClipProjection = Mul(Top(Projection), fastClipProjection);
    }

    // The per-draw transforms into the vertex shader constants (CommitVertexShaderTransforms).
    void Commit(Constants& c, const float fogParams[4], float fogZ, bool reversed)
    {
        if (reversed != reversedZ) { reversedZ = reversed; changed[Projection] = true; }
        // A draw with bones takes the model matrix with its palette (CommitBones) and does not read the model-view-projection,
        // so a model matrix that changed meanwhile stays owed to the next draw without bones.
        modelOwed = modelOwed || changed[Model];
        bool view = changed[View], proj = changed[Projection], model = modelOwed && bones < 1;
        if (view)
        {
            float cam[4] = { camera[0], camera[1], camera[2], fogZ };
            c.SetVs(VsFogParams, fogParams, 1);
            c.SetVs(VsCameraPos, cam, 1);
        }
        if (view || proj)
        {
            M4 t = Transpose(Mul(Top(View), ShaderProjection()));
            c.SetVs(VsViewProj, t.F(), 4);
            M4 n = Transpose(Mul(Top(View), Top(Projection)));
            c.SetVs(VsViewProjRow3, n.F() + 8, 1);
        }
        if (view || model || proj)
        {
            M4 mv = Mul(Top(Model), Top(View));
            M4 t = Transpose(Mul(mv, ShaderProjection()));
            c.SetVs(VsModelViewProj, t.F(), 4);
            M4 n = Transpose(Mul(mv, Top(Projection)));
            c.SetVs(VsModelViewProjRow3, n.F() + 8, 1);
        }
        if (model)
        {
            M4 t = Transpose(Top(Model));
            c.SetVs(VsModel, t.F(), 3);
            modelOwed = false;
        }
        changed[Model] = changed[View] = changed[Projection] = false;
    }

    // SetSkinningMatrices / SetVertexShaderStateSkinningMatrices: the model matrix is bone 0.
    void CommitBones(Constants& c)
    {
        M4 t = Transpose(Top(Model));
        memcpy(boneMatrices[0], t.F(), 48);
        int n = maxBoneLoaded + 1;
        if (n < 1) n = 1;
        if (n > 53) n = 53;
        lastBonesSent = n;
        maxBoneLoaded = 0;
        modelOwed = modelOwed || changed[Model];   // the palette has the model matrix now; the model-view-projection does not
        changed[Model] = false;
        c.SetVs(VsModel, boneMatrices[0], n * 3);
    }
};
}  // namespace sa12
