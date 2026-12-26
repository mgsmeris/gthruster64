// Tests of the reversed depth convention (depth.h, gfx_reversed_z): the depth state of a pipeline for each
// depth format, and the same synthetic scene drawn on a device of each convention. The stock device is
// measured first, the switch is turned on and the device made again, and the scene is measured again; the
// device is made again as it was at the end. Included by sa12test.cpp after scenefxtest.inc.

extern "C" void Sa12DepthConvention(bool* reversed, int* frameDepthFormat);
extern "C" void Sa12DepthState(StateSnapshot_t snapshot, int depthFormat, int* depthFunc, bool* depthEnable, int* bias, float* slope);

namespace reversedz
{
constexpr int Funcs = 8, Relations = 3, FightDistances = 3, FightGaps = 4;
constexpr float FightDistance[FightDistances] = { 1000.0f, 8000.0f, 20000.0f };
constexpr float FightGap[FightGaps] = { 0.1f, 0.25f, 0.5f, 1.0f };
constexpr float RelationDistance[Relations] = { 500.0f, 1000.0f, 2000.0f };      // nearer than, level with and behind the surface the probe is compared with
constexpr float NearPlane = 7.0f, FarPlane = 30000.0f, ProbeShare = 0.2f;

struct Snapshots
{
    StateSnapshot_t func[Funcs];        // each depth function, depth writes off
    StateSnapshot_t lessEqualWrite;     // the default test with writes
    StateSnapshot_t decal;              // NEARER with the decal offset, writes off
};

// What one scene measured: pixels counted by occlusion queries.
struct Measured
{
    int fight[FightDistances][FightGaps];   // far quad pixels that showed through the nearer quad of the same size on screen
    int pass[Funcs][Relations];             // pixels each depth function let a probe draw against a surface it was drawn after
    int unobstructed = 0;                   // the probe alone
    int afterClear = 0;                     // the probe far behind where a surface was, after the depth was cleared
    int decal = 0, decalControl = 0;        // a decal on the surface it covers, with and without its offset
    int viewModelOff = 0, viewModelOn = 0;  // a probe behind a surface, in the full depth range and in the view model's
    int creaseDarkest = 0, flatDarkest = 0; // ambient occlusion on a synthetic depth
    float creaseMean = 0;
    bool ok = false;
};

// ShaderDepthFunc_t order: whether a probe in each relation passes (nearer, level, farther)
constexpr bool Expected[Funcs][Relations] = {
    { false, false, false },    // never
    { true, false, false },     // nearer
    { false, true, false },     // equal
    { true, true, false },      // nearer or equal
    { false, false, true },     // farther
    { true, false, true },      // not equal
    { false, true, true },      // farther or equal
    { true, true, true },       // always
};

inline Snapshots MakeSnapshots(IShaderShadow* shadow, IShaderAPI* api)
{
    Snapshots s{};
    auto make = [&](ShaderDepthFunc_t func, bool write, PolygonOffsetMode_t offset)
    {
        shadow->SetDefaultState();
        shadow->SetVertexShader("vertexlit_and_unlit_generic_vs30", 0);
        shadow->SetPixelShader("vertexlit_and_unlit_generic_ps30", 0);
        int tc[1] = { 2 };
        shadow->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_COLOR, 1, tc, 0);
        shadow->DepthFunc(func);
        shadow->EnableDepthWrites(write);
        shadow->EnablePolyOffset(offset);
        return api->TakeSnapshot();
    };
    for (int f = 0; f < Funcs; f++) s.func[f] = make(ShaderDepthFunc_t(f), false, SHADER_POLYOFFSET_DISABLE);
    s.lessEqualWrite = make(SHADER_DEPTHFUNC_NEAREROREQUAL, true, SHADER_POLYOFFSET_DISABLE);
    s.decal = make(SHADER_DEPTHFUNC_NEARER, false, SHADER_POLYOFFSET_DECAL);
    return s;
}

// The scene of every check, drawn with a perspective projection of Source's planes (7 and 30000) and
// measured with occlusion queries (the test material draws black, so pixels are counted, not read).
inline Measured DrawScene(IShaderAPI* api, IShaderDevice* dev, IMaterial* mat, const Snapshots& snaps)
{
    Measured m{};
    const StateSnapshot_t keep = g_testSnap;
    int bw = 0, bh = 0; dev->GetBackBufferDimensions(bw, bh);
    api->Bind(mat);
    auto setup = [&]
    {
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearBuffers(true, true, true, bw, bh);
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->PerspectiveX(90, double(bw) / bh, NearPlane, FarPlane);
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
    };
    // a square facing the camera at this distance in front of it, half this wide
    auto quad = [&](StateSnapshot_t snapshot, float distance, float half)
    {
        g_testSnap = snapshot;
        IMesh* mesh = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        MeshDesc_t md; mesh->LockMesh(4, 6, md);
        for (int i = 0; i < 4; i++)
        {
            float* p = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(md.m_pPosition) + i * md.m_VertexSize_Position);
            p[0] = (i & 1 ? half : -half); p[1] = (i >> 1 ? half : -half); p[2] = -distance;
            uint8_t* c = md.m_pColor + i * md.m_VertexSize_Color; c[0] = c[1] = c[2] = c[3] = 255;
        }
        const unsigned short q[6] = { 0, 2, 1, 1, 2, 3 };       // clockwise with y up, as the state tests draw
        for (int i = 0; i < 6; i++) md.m_pIndices[i] = static_cast<unsigned short>(md.m_nFirstVertex + q[i]);
        mesh->UnlockMesh(4, 6, md);
        mesh->Draw();
    };
    auto counted = [&](auto draw)
    {
        ShaderAPIOcclusionQuery_t query = api->CreateOcclusionQueryObject();
        api->BeginOcclusionQueryDrawing(query);
        draw();
        api->EndOcclusionQueryDrawing(query);
        int n = api->OcclusionQuery_GetNumPixelsRendered(query, false);
        for (int tries = 0; n == OCCLUSION_QUERY_RESULT_PENDING && tries < 4; tries++) { dev->Present(); setup(); n = api->OcclusionQuery_GetNumPixelsRendered(query, false); }
        if (n == OCCLUSION_QUERY_RESULT_PENDING) n = api->OcclusionQuery_GetNumPixelsRendered(query, true);
        api->DestroyOcclusionQueryObject(query);
        return n;
    };
    // every square covers the same share of the screen at any distance: ProbeShare of its half width
    auto probe = [&](StateSnapshot_t snapshot, float distance) { quad(snapshot, distance, ProbeShare * distance); };

    // far apart in the buffer's own terms: a square and one a little behind it, the far one drawn second
    for (int d = 0; d < FightDistances; d++)
        for (int g = 0; g < FightGaps; g++)
        {
            const float front = FightDistance[d], behind = front + FightGap[g];
            setup();
            quad(snaps.lessEqualWrite, front, 0.5f * front);
            m.fight[d][g] = counted([&] { quad(snaps.func[SHADER_DEPTHFUNC_NEAREROREQUAL], behind, 0.4f * behind); });
        }

    // every depth function against a surface drawn before
    setup();
    m.unobstructed = counted([&] { probe(snaps.func[SHADER_DEPTHFUNC_ALWAYS], RelationDistance[1]); });
    for (int f = 0; f < Funcs; f++)
        for (int r = 0; r < Relations; r++)
        {
            setup();
            quad(snaps.lessEqualWrite, RelationDistance[1], 0.5f * RelationDistance[1]);
            m.pass[f][r] = counted([&] { probe(snaps.func[f], RelationDistance[r]); });
        }

    // the clear: a surface drawn, the depth cleared, and a probe almost at the far plane passes
    setup();
    quad(snaps.lessEqualWrite, RelationDistance[1], 0.5f * RelationDistance[1]);
    api->ClearBuffers(false, true, false, bw, bh);
    m.afterClear = counted([&] { probe(snaps.func[SHADER_DEPTHFUNC_NEAREROREQUAL], 29000.0f); });

    // a surface, then a probe drawn after it (each measurement starts from a clear buffer: reading a query may present the frame)
    auto afterSurface = [&](StateSnapshot_t snapshot, float distance)
    {
        setup();
        quad(snaps.lessEqualWrite, RelationDistance[1], 0.5f * RelationDistance[1]);
        return counted([&] { probe(snapshot, distance); });
    };
    // a decal on the surface it covers: the offset puts it in front, without it NEARER fails at equal depth
    m.decal = afterSurface(snaps.decal, RelationDistance[1]);
    m.decalControl = afterSurface(snaps.func[SHADER_DEPTHFUNC_NEARER], RelationDistance[1]);

    // the view model's depth range (0 to 0.1): behind the surface in the full range, in front of everything in its own
    m.viewModelOff = afterSurface(snaps.func[SHADER_DEPTHFUNC_NEARER], RelationDistance[2]);
    ShaderViewport_t viewModel; viewModel.Init(0, 0, bw, bh, 0.0f, 0.1f);
    setup();
    quad(snaps.lessEqualWrite, RelationDistance[1], 0.5f * RelationDistance[1]);
    api->SetViewports(1, &viewModel);
    m.viewModelOn = counted([&] { probe(snaps.func[SHADER_DEPTHFUNC_NEARER], RelationDistance[2]); });
    ShaderViewport_t full; full.Init(0, 0, bw, bh, 0.0f, 1.0f);
    api->SetViewports(1, &full);

    // ambient occlusion on a synthetic depth: a flat wall untouched, a floor meeting it darkened
    const TestCamera cam(bw, bh);
    const float projection[5] = { cam.xScale, cam.yScale, cam.zScale(), cam.zBias(), 1.0f };
    std::vector<float> depth(size_t(bw) * bh);
    std::vector<uint8_t> after(size_t(bw) * bh * 4);
    const float wall = 300.0f, floor = -100.0f;
    auto run = [&]
    {
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->ClearColor3ub(255, 255, 255);
        api->ClearBuffers(true, false, false, bw, bh);
        const bool done = Sa12RunOcclusion(depth.data(), bw, bh, projection);
        api->ReadPixels(0, 0, bw, bh, after.data(), IMAGE_FORMAT_BGRA8888);   // grey: every channel is the same
        return done;
    };
    auto interior = [&](int x, int y) { return x >= 8 && x < bw - 8 && y >= 8 && y < bh - 8; };
    for (size_t i = 0; i < depth.size(); i++) depth[i] = cam.DepthAt(wall);
    bool ok = run();
    m.flatDarkest = Measure(after, bw, bh, interior).darkest;
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++)
        {
            float rx, ry; cam.Ray(x, y, bw, bh, rx, ry);
            depth[size_t(y) * bw + x] = cam.DepthAt(ry < 0.0f ? (std::min)(wall, floor / ry) : wall);
        }
    ok = run() && ok;
    const DarkeningStats crease = Measure(after, bw, bh, [&](int x, int y) { float rx, ry; cam.Ray(x, y, bw, bh, rx, ry); return interior(x, y) && ry < 0.0f && floor / ry > wall - 40.0f && floor / ry < wall; });
    m.creaseDarkest = crease.darkest; m.creaseMean = float(crease.mean);
    m.ok = ok;
    g_testSnap = keep;
    return m;
}

// The depth state a snapshot gives a pipeline, for a depth buffer of each convention (it follows the format only).
inline void StateTests(IShaderShadow* shadow, IShaderAPI* api)
{
    printf("reversed depth: pipeline state by depth format\n");
    const Snapshots snaps = MakeSnapshots(shadow, api);
    const D3D12_COMPARISON_FUNC stock[Funcs] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL, D3D12_COMPARISON_FUNC_LESS_EQUAL,
                                                 D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL, D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
    const D3D12_COMPARISON_FUNC reversed[Funcs] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_EQUAL, D3D12_COMPARISON_FUNC_GREATER_EQUAL,
                                                    D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_NOT_EQUAL, D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
    int badStock = 0, badReversed = 0;
    for (int f = 0; f < Funcs; f++)
    {
        int func, bias; bool enabled; float slope;
        Sa12DepthState(snaps.func[f], DXGI_FORMAT_D24_UNORM_S8_UINT, &func, &enabled, &bias, &slope);
        badStock += func != int(stock[f]) || !enabled;
        Sa12DepthState(snaps.func[f], DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &func, &enabled, &bias, &slope);
        badReversed += func != int(reversed[f]) || !enabled;
        Sa12DepthState(snaps.func[f], DXGI_FORMAT_D32_FLOAT, &func, &enabled, &bias, &slope);
        badReversed += func != int(reversed[f]) || !enabled;
        Sa12DepthState(snaps.func[f], DXGI_FORMAT_D16_UNORM, &func, &enabled, &bias, &slope);
        badStock += func != int(stock[f]);
    }
    char d[200]; snprintf(d, sizeof d, "%d wrong on the 16 and 24 bit buffers, %d wrong on the float ones", badStock, badReversed);
    Check(badStock == 0 && badReversed == 0, "each depth function: as before on a UNORM buffer, mirrored on a float one (equal, not equal, never and always stay)", d);

    int func, bias; bool enabled; float slope;
    Sa12DepthState(snaps.decal, DXGI_FORMAT_D24_UNORM_S8_UINT, &func, &enabled, &bias, &slope);
    Check(bias == -64 && slope == -2.0f, "decal offset on a 24 bit buffer is what it was", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());
    Sa12DepthState(snaps.decal, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &func, &enabled, &bias, &slope);
    Check(bias == 64 && slope == 2.0f, "decal offset on a reversed buffer pushes the other way by the same amount", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());

    shadow->SetDefaultState();
    shadow->EnablePolyOffset(SHADER_POLYOFFSET_SHADOW_BIAS);
    const StateSnapshot_t shadowMap = api->TakeSnapshot();
    Sa12DepthState(shadowMap, DXGI_FORMAT_D16_UNORM, &func, &enabled, &bias, &slope);
    Check(bias == 7 && slope == 2.0f, "shadow map bias on a 16 bit buffer is what it was", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());
    Sa12DepthState(shadowMap, DXGI_FORMAT_D32_FLOAT, &func, &enabled, &bias, &slope);
    Check(bias == -26844 && slope == -2.0f, "shadow map bias on a float buffer: sixteen of the float's steps for one of stock's, pushed the reversed way", (std::to_string(bias) + ", " + std::to_string(slope)).c_str());

    shadow->SetDefaultState();
    shadow->EnableDepthTest(false);
    const StateSnapshot_t noTest = api->TakeSnapshot();
    Sa12DepthState(noTest, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &func, &enabled, &bias, &slope);
    Check(!enabled && func == int(D3D12_COMPARISON_FUNC_ALWAYS), "no depth test stays off on a reversed buffer", "");
    api->ClearSnapshots();
}

inline void CheckMeasured(const Measured& m, bool reversed, const char* name)
{
    char d[300];
    Check(m.ok, "the scene draws and the occlusion runs", name);
    int worstFight = 0;
    for (int dist = 0; dist < FightDistances; dist++) for (int g = 0; g < FightGaps; g++) worstFight = (std::max)(worstFight, m.fight[dist][g]);
    if (reversed)
    {
        snprintf(d, sizeof d, "far quad pixels showing through: %d at best-resolved distances, %d at 20000", (std::max)(m.fight[0][0], m.fight[1][0]), m.fight[2][0]);
        Check(worstFight == 0, "reversed: a square 0.1 to 1 unit behind another is hidden by it, at 1000, 8000 and 20000 units", d);
    }
    else
    {
        int fighting = 0; for (int g = 0; g < FightGaps; g++) fighting += m.fight[2][g] > 0;
        snprintf(d, sizeof d, "%d of %d gaps show the square behind it at 20000 units (%d pixels at 0.1)", fighting, FightGaps, m.fight[2][0]);
        Check(fighting > 0, "stock: a square a fraction of a unit behind another at 20000 units fights with it (a 24 bit step is 3 units there)", d);
    }
    Check(m.unobstructed > 1000, "the probe covers a good part of the screen", std::to_string(m.unobstructed).c_str());
    int wrong = 0;
    for (int f = 0; f < Funcs; f++)
        for (int r = 0; r < Relations; r++)
        {
            const bool passes = m.pass[f][r] >= m.unobstructed * 99 / 100;
            const bool blocked = m.pass[f][r] == 0;
            if (Expected[f][r] ? !passes : !blocked) { wrong++; printf("    depth function %d, relation %d: %d of %d pixels\n", f, r, m.pass[f][r], m.unobstructed); }
        }
    Check(wrong == 0, "every depth function passes and blocks exactly what Direct3D 9 does against a nearer, a level and a farther surface", name);
    Check(m.afterClear >= m.unobstructed * 99 / 100, "a depth clear leaves everything farther than any surface", std::to_string(m.afterClear).c_str());
    snprintf(d, sizeof d, "%d pixels with the offset, %d without", m.decal, m.decalControl);
    Check(m.decal >= m.unobstructed * 99 / 100 && m.decalControl == 0, "a decal's offset brings it in front of the surface it lies on (NEARER fails without it)", d);
    snprintf(d, sizeof d, "%d pixels in the full range, %d in 0 to 0.1", m.viewModelOff, m.viewModelOn);
    Check(m.viewModelOff == 0 && m.viewModelOn >= m.unobstructed * 99 / 100, "a draw in the view model's depth range (0 to 0.1) is in front of the scene, outside it behind", d);
    snprintf(d, sizeof d, "flat wall darkest %d, crease darkest %d, mean %.1f", m.flatDarkest, m.creaseDarkest, m.creaseMean);
    Check(m.flatDarkest >= 252 && m.creaseDarkest < 235, "ambient occlusion on the depth: the flat wall is not darkened, the crease is", d);
}

// Tests of the textures made as depth targets for a convention: their comparison sampler.
inline void DepthTextureTests(IShaderAPI* api, bool reversed)
{
    ShaderAPITextureHandle_t depth = api->CreateDepthTexture(IMAGE_FORMAT_NV_DST24, 64, 64, "reversed depth test", true);
    D3D12_SAMPLER_DESC sampler{};
    const bool found = Sa12SamplerOf(depth, &sampler);
    Check(found && sampler.ComparisonFunc == (reversed ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL),
          "the comparison sampler of a depth texture follows the convention (a shadow lookup lit when not behind the map)", std::to_string(found ? int(sampler.ComparisonFunc) : -1).c_str());
    api->DeleteTexture(depth);
}

inline void ReversedZTests(IShaderAPI* api, IShaderDevice* dev, IShaderShadow* shadow, IMaterial* mat, HWND window)
{
    printf("reversed depth\n");
    char d[200], first[300];
    int keepW = 0, keepH = 0; dev->GetBackBufferDimensions(keepW, keepH);
    ShaderDeviceInfo_t mode;
    mode.m_DisplayMode.m_nWidth = keepW; mode.m_DisplayMode.m_nHeight = keepH; mode.m_bWindowed = true; mode.m_nBackBufferCount = 1;

    bool isReversed = true; int format = 0;
    Sa12DepthConvention(&isReversed, &format);
    snprintf(d, sizeof d, "depth buffer format %d", format);
    Check(!isReversed && format == DXGI_FORMAT_D24_UNORM_S8_UINT, "gfx_reversed_z off: the depth buffer is the reference's D24S8", d);
    StateTests(shadow, api);
    DepthTextureTests(api, false);
    const Snapshots snaps = MakeSnapshots(shadow, api);
    const Measured stock = DrawScene(api, dev, mat, snaps);
    CheckMeasured(stock, false, "gfx_reversed_z off");

    SetQuality(false, false, false, false, false, false, true);
    Check(api->SetMode(window, 0, mode), "the device is made again with gfx_reversed_z on", "");
    Sa12DepthConvention(&isReversed, &format);
    snprintf(d, sizeof d, "depth buffer format %d", format);
    Check(isReversed && format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "gfx_reversed_z on: the depth buffer is D32_FLOAT_S8X24", d);
    DepthTextureTests(api, true);
    const Measured flipped = DrawScene(api, dev, mat, snaps);
    CheckMeasured(flipped, true, "gfx_reversed_z on");
    snprintf(d, sizeof d, "stock crease mean %.1f, reversed %.1f; flat wall darkest %d and %d", stock.creaseMean, flipped.creaseMean, stock.flatDarkest, flipped.flatDarkest);
    Check(fabsf(stock.creaseMean - flipped.creaseMean) < 2.0f && abs(stock.flatDarkest - flipped.flatDarkest) <= 1, "ambient occlusion gives the same picture in both conventions", d);
    // DLAA, where its module runs: NGX reads the 32-bit depth buffer of this convention, told by its create flag
    if (Sa12AaMethodAvailable(aatest::Dlaa))
    {
        Sa12SetAaMethod(aatest::Dlaa); dev->Present();
        // while its module starts on the new device, and until its instance is made, TAA stands in
        const uint64_t before = Sa12AaModulePasses(aatest::Dlaa), temporalBefore = aatest::ReadStats().temporal;
        const bool starting = Sa12AaModuleStarting(aatest::Dlaa);
        int startFrames = 0;
        for (; Sa12AaModuleStarting(aatest::Dlaa); startFrames++) { DrawScene(api, dev, mat, snaps); Sleep(5); }
        const uint64_t stoodIn = aatest::ReadStats().temporal - temporalBefore;
        snprintf(d, sizeof d, "%d scenes drawn during the start, %llu passes of TAA", startFrames, (unsigned long long)stoodIn);
        Check(starting && Sa12AaModulePasses(aatest::Dlaa) == before && stoodIn >= uint64_t(startFrames), "TAA stands in while DLAA's module starts", d);
        for (int tries = 0; tries < 200 && Sa12AaModulePasses(aatest::Dlaa) == before; tries++) { DrawScene(api, dev, mat, snaps); Sleep(5); }
        CheckMeasured(DrawScene(api, dev, mat, snaps), true, "gfx_reversed_z on, DLAA");
        snprintf(d, sizeof d, "method %d after the scene's frames, %llu of them DLAA's", Sa12GetAaMethod(), (unsigned long long)(Sa12AaModulePasses(aatest::Dlaa) - before));
        Check(Sa12GetAaMethod() == aatest::Dlaa && Sa12AaModulePasses(aatest::Dlaa) > before, "DLAA runs with reversed depth", d);
        Sa12SetAaMethod(aatest::None); dev->Present();
    }
    int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with reversed depth", d);

    SetQuality(false, false, false);
    Check(api->SetMode(window, 0, mode), "the device is made again as it was", "");
    Sa12DepthConvention(&isReversed, &format);
    Check(!isReversed && format == DXGI_FORMAT_D24_UNORM_S8_UINT, "off again: the depth buffer is the reference's again", "");
}
}   // namespace reversedz
