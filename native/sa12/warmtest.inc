// The warm-up's tests (warmup.h), included by sa12test.cpp. A session is a process of its own
// (sa12test warm <bin> <folder> <mode> <snapshots>), so what a second visit finds is what the
// first one wrote: the shader cache, the record of drawn pipelines and the pipeline library.
// A session loads a map (snapshots taken, as materials precache), starts its first frame and
// draws every snapshot once per frame until no draw is skipped.
struct Sa12WarmNumbers { uint64_t made, loaded, shared, failed, urgent, makeUs, loadUs, outstanding, recorded, waits, left, skipped, onDraw, rejected; double waitMs, worstFrameMs; };
extern "C" void Sa12SetWarmup(bool on, const wchar_t* dir);
extern "C" void Sa12WarmTest(int state, const char* map, int capMs);
extern "C" void Sa12WarmStats(Sa12WarmNumbers* o);
extern "C" const char* Sa12EngineMethods(void* const* vt);
extern "C" uint64_t Sa12Hash(const void* p, size_t n);
extern "C" void Sa12SetInstancing(bool on);
extern "C" void Sa12GroupDraws(bool on);
extern "C" void Sa12InstancingStats(uint64_t* held, uint64_t* draws, uint64_t* instances);

struct WarmResult
{
    uint64_t pixels = 0;                   // hash of the finished frame
    uint64_t firstSkipped = 0;             // draws missing in the first frame
    uint64_t compiled = 0, inGame = 0;     // shaders compiled before the first frame was drawn; after
    uint64_t disk = 0;
    int frames = 0, errors = 0;
    double firstMs = 0;                    // the first frame's draws
    uint64_t firstHeld = 0;                // of these, the ones held to be drawn instanced
    uint64_t reads = 0, readBytes = 0;     // of the process, from the first draw to the complete frame
    Sa12WarmNumbers before{}, after{};     // before the first draw; at the end
};

static const int WarmTile = 16;
// mode: off (no warm-up), on, cap (50 ms), other (another map, whose materials write no depth:
// snapshots never drawn before, of shaders that were), props (opaque passes of static props, drawn instanced),
// models (the same passes drawn one by one)
static int WarmSession(int argc, char** argv)
{
    if (argc < 6) return 2;
    std::string bin = argv[2], folder = argv[3], mode = argv[4];
    int count = atoi(argv[5]);
    std::wstring dir(folder.begin(), folder.end());
    sa12::Sa12SetLog([](const char* l) { printf("    log: %s\n", l); }, nullptr);
    std::string root = bin.substr(0, bin.rfind('\\')); root = root.substr(0, root.rfind('\\'));
    std::wstring wroot(root.begin(), root.end());
    Sa12SetGameRoot(wroot.c_str());
    if (!getenv("SA12_BENCH")) SetEnvironmentVariableA("SA12_DEBUG", "1");
    auto* sm = Sa12Shaders();
    sm->SetCacheDir(dir);
    sm->async = true;
    sm->Open(wroot);
    bool warm = mode != "off";
    Sa12SetWarmup(warm, nullptr);
    const bool props = mode == "props", opaque = props || mode == "models";
    Sa12SetInstancing(props);
    Sa12WarmTest(1, "", mode == "cap" ? 50 : 60000);

    auto* mgr = static_cast<IShaderDeviceMgr*>(sa12::Sa12CreateInterface(SHADER_DEVICE_MGR_INTERFACE_VERSION, nullptr));
    if (!mgr || mgr->Init() != INIT_OK) return 3;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"sa12warm";
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, L"sa12warm", L"sa12warm", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    ShaderDeviceInfo_t m;
    m.m_DisplayMode.m_nWidth = 640; m.m_DisplayMode.m_nHeight = 480; m.m_bWindowed = true; m.m_nBackBufferCount = 1;
    if (!mgr->SetMode(w, 0, m)) return 4;
    auto* api = static_cast<IShaderAPI*>(sa12::Sa12CreateInterface(SHADERAPI_INTERFACE_VERSION, nullptr));
    auto* dev = static_cast<IShaderDevice*>(sa12::Sa12CreateInterface(SHADER_DEVICE_INTERFACE_VERSION, nullptr));
    auto* sh = static_cast<IShaderShadow*>(sa12::Sa12CreateInterface(SHADERSHADOW_INTERFACE_VERSION, nullptr));

    // the map loads: its name is known, then the materials are snapshotted
    WarmResult r;
    const char* map = mode == "other" ? "gm_othertest" : "gm_warmtest";
    Sa12WarmTest(2, map, mode == "cap" ? 50 : 60000);
    api->BeginFrame();
    std::vector<StateSnapshot_t> snaps;
    int tc[1] = { 2 };
    // pixel shaders that exist, with eight alpha tests each (an alpha test is a shader variant)
    std::vector<int> statics;
    for (int s = 0; s < 4000 && int(statics.size()) < (count + 31) / 32; s++) if (sm->DynamicCount("vertexlit_and_unlit_generic_ps30", true, s) > 0) statics.push_back(s);
    for (int i = 0; i < count && !statics.empty(); i++)
    {
        static const ShaderBlendFactor_t src[4] = { SHADER_BLEND_ONE, SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_DST_COLOR, SHADER_BLEND_ONE_MINUS_DST_COLOR };
        sh->SetDefaultState();
        sh->SetVertexShader("vertexlit_and_unlit_generic_vs30", 0);
        sh->SetPixelShader("vertexlit_and_unlit_generic_ps30", statics[size_t(i / 32) % statics.size()]);
        sh->VertexShaderVertexFormat(VERTEX_POSITION | VERTEX_COLOR, 1, tc, 0);
        if (i & 7) { sh->EnableAlphaTest(true); sh->AlphaFunc(ShaderAlphaFunc_t((i & 7) - 1), 0.5f); }
        sh->EnableCulling(false);
        if (!opaque) { sh->EnableBlending(true); sh->BlendFunc(src[(i >> 3) & 3], (i >> 3) & 1 ? SHADER_BLEND_ONE_MINUS_SRC_ALPHA : SHADER_BLEND_ZERO); }
        if (mode == "other") sh->EnableDepthWrites(false);
        snaps.push_back(api->TakeSnapshot());
    }
    // the end of the loading screen
    Sa12WarmTest(3, map, mode == "cap" ? 50 : 60000);
    api->BeginFrame();
    Sa12WarmStats(&r.before);
    r.compiled = sm->compiled; uint64_t asked = sm->compiled - sm->prefetched; r.disk = sm->diskHits;

    g_testApi = api;
    g_materialConsts = true;
    g_testFormat = VERTEX_POSITION | VERTEX_COLOR | VERTEX_TEXCOORD_SIZE(0, 2);
    static void* vt[101];
    for (auto& e : vt) e = reinterpret_cast<void*>(&FakeZero);
    vt[Slot(&IMaterial::GetVertexFormat)] = reinterpret_cast<void*>(&FakeFormat);
    vt[72] = reinterpret_cast<void*>(&FakeDrawMesh);
    FakeMaterial fm{ vt };
    IMaterial* mat = reinterpret_cast<IMaterial*>(&fm);
    api->Bind(mat);
    uint8_t texel[4] = { 180, 120, 60, 160 };
    ShaderAPITextureHandle_t tex = api->CreateTexture(1, 1, 1, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "warm", "test");
    api->ModifyTexture(tex);
    api->TexImage2D(0, 0, IMAGE_FORMAT_RGBA8888, 0, 1, 1, IMAGE_FORMAT_RGBA8888, false, texel);
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    static std::vector<uint8_t> img(640 * 480 * 4);
    IO_COUNTERS io0{}, io1{};
    GetProcessIoCounters(GetCurrentProcess(), &io0);
    for (int frame = 0; frame < 4000; frame++)
    {
        Sa12WarmNumbers n0, n1; uint64_t s0 = sm->waits;
        Sa12WarmStats(&n0);
        if (frame) api->BeginFrame();
        api->ClearColor4ub(40, 80, 120, 255);
        api->ClearBuffers(true, true, true, 640, 480);
        api->MatrixMode(MATERIAL_PROJECTION); api->LoadIdentity(); api->Ortho(0, 0, 640, 480, -1, 1);
        api->MatrixMode(MATERIAL_VIEW); api->LoadIdentity();
        api->MatrixMode(MATERIAL_MODEL); api->LoadIdentity();
        uint64_t held0, held1, instancedDraws, instances;
        Sa12InstancingStats(&held0, &instancedDraws, &instances);
        Sa12GroupDraws(props);
        LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
        for (size_t i = 0; i < snaps.size(); i++)
        {
            g_testSnap = snaps[i];
            for (int s = 0; s < 8; s++) api->BindTexture(Sampler_t(s), tex);
            IMesh* mesh = api->GetDynamicMeshEx(mat, g_testFormat, 0, true, nullptr, nullptr);
            mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
            MeshDesc_t d; mesh->LockMesh(4, 6, d);
            float x = float(int(i) % (640 / WarmTile) * WarmTile), y = float(int(i) / (640 / WarmTile) * WarmTile);
            for (int k = 0; k < 4; k++)
            {
                float* p = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(d.m_pPosition) + k * d.m_VertexSize_Position);
                p[0] = x + float(k & 1) * (WarmTile - 2); p[1] = y + float(k >> 1) * (WarmTile - 2); p[2] = 0;
                uint8_t* c = d.m_pColor + k * d.m_VertexSize_Color; c[0] = uint8_t(60 * k); c[1] = 200; c[2] = uint8_t(i); c[3] = uint8_t(70 + 60 * k);
                float* t = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(d.m_pTexCoord[0]) + k * d.m_VertexSize_TexCoord[0]); t[0] = t[1] = 0.5f;
            }
            static const unsigned short both[6] = { 0, 2, 1, 1, 2, 3 };
            for (int k = 0; k < 6; k++) d.m_pIndices[k] = static_cast<unsigned short>(d.m_nFirstVertex + both[k]);
            mesh->UnlockMesh(4, 6, d);
            mesh->Draw();
        }
        QueryPerformanceCounter(&t1);
        Sa12GroupDraws(false);
        Sa12InstancingStats(&held1, &instancedDraws, &instances);
        const bool allHeld = !props || held1 - held0 == snaps.size();
        Sa12WarmStats(&n1);
        uint64_t missing = (n1.skipped - n0.skipped) + (sm->waits - s0);
        if (!frame) { r.firstHeld = held1 - held0; r.firstSkipped = missing; r.firstMs = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart); }
        r.frames++;
        if (!missing) api->ReadPixels(0, 0, 640, 480, img.data(), IMAGE_FORMAT_RGBA8888);
        dev->Present();
        if (!missing && allHeld) break;
        Sleep(5);
    }
    GetProcessIoCounters(GetCurrentProcess(), &io1);
    r.reads = io1.ReadOperationCount - io0.ReadOperationCount; r.readBytes = io1.ReadTransferCount - io0.ReadTransferCount;
    r.pixels = Sa12Hash(img.data(), img.size());
    if (warm)
        for (int i = 0; i < 12000; i++) { Sa12WarmStats(&r.after); if (!r.after.outstanding) break; Sleep(5); }
    Sa12WarmStats(&r.after);
    r.inGame = sm->compiled - sm->prefetched - asked;      // those made ahead do not count
    uint64_t draws = 0, psos = 0, skipped = 0; const char* err = "";
    Sa12DrawStats(&draws, &psos, &skipped, &err);
    char first[300] = ""; r.errors = Sa12DebugErrors(first, sizeof first);
    int colours = 0;                            // the picture is not just the clear colour
    for (size_t i = 0; i < img.size(); i += 4) colours += img[i] != 40 || img[i + 1] != 80;
    printf("    session %s: %zu snapshots, %d pixels drawn, %llu draws skipped for good%s%s%s%s\n", mode.c_str(), snaps.size(), colours, (unsigned long long)skipped, *err ? ", " : "", err,
           r.errors > 0 ? ", " : "", r.errors > 0 ? first : "");
    if (skipped || *err || colours < count) r.errors = 1000;
    api->DeleteTexture(tex);
    mgr->Shutdown();
    DestroyWindow(w);
    if (FILE* f = fopen((folder + "\\result.bin").c_str(), "wb")) { fwrite(&r, sizeof r, 1, f); fclose(f); }
    fflush(stdout);
    return 0;
}

static void WarmupTests(const std::string& bin)
{
    printf("warm-up\n");
    char d[400];
    // the engine's three methods in the installed engine.dll (mapped, not run)
    if (HMODULE e = LoadLibraryExA((bin + "\\engine.dll").c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES))
    {
        const char* why = Sa12EngineMethods(reinterpret_cast<void* const*>(reinterpret_cast<uint8_t*>(e) + 0x3A62E8));
        Check(!why, "IsInGame, IsDrawingLoadingImage and GetLevelName have the known code in the installed engine.dll", why ? why : "");
        FreeLibrary(e);
    }
    else Check(false, "engine.dll mapped");

    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string folder = exe; folder = folder.substr(0, folder.rfind('\\')) + "\\warmup-test";
    CreateDirectoryA(folder.c_str(), nullptr);
    auto wipe = [&](const char* pattern)
    {
        WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA((folder + "\\" + pattern).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileA((folder + "\\" + fd.cFileName).c_str());
        while (FindNextFileA(h, &fd));
        FindClose(h);
    };
    auto library = [&]() -> std::string
    {
        WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA((folder + "\\pipelines-*.lib").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return {};
        FindClose(h);
        return folder + "\\" + fd.cFileName;
    };
    auto read = [](const std::string& p) { std::vector<uint8_t> b; if (FILE* f = fopen(p.c_str(), "rb")) { fseek(f, 0, SEEK_END); b.resize(size_t(ftell(f))); fseek(f, 0, SEEK_SET); if (fread(b.data(), 1, b.size(), f) != b.size()) b.clear(); fclose(f); } return b; };
    auto write = [](const std::string& p, const std::vector<uint8_t>& b) { if (FILE* f = fopen(p.c_str(), "wb")) { fwrite(b.data(), 1, b.size(), f); fclose(f); } };
    int count = getenv("SA12_BENCH") ? 960 : 96;
    auto session = [&](const char* mode)
    {
        WarmResult r; r.errors = 2000;
        DeleteFileA((folder + "\\result.bin").c_str());
        std::string cmd = std::string("\"") + exe + "\" warm \"" + bin + "\" \"" + folder + "\" " + mode + " " + std::to_string(count);
        STARTUPINFOA si{ sizeof si }; PROCESS_INFORMATION pi{};
        fflush(stdout);
        if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return r;
        if (WaitForSingleObject(pi.hProcess, 600000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 9);     // our own child
        DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        auto b = read(folder + "\\result.bin");
        if (code == 0 && b.size() == sizeof r) memcpy(&r, b.data(), sizeof r);
        else printf("    session %s ended with code %lu\n", mode, code);
        printf("    %s: waited %.0f ms; pipelines made %llu (%.1f ms each), loaded %llu (%.2f ms each), shared %llu, failed %llu; shaders compiled before the first frame %llu, after %llu, from disk %llu; first frame %.1f ms, %llu draws missing; complete after %d frames; asked by draws %llu; worst frame waited %.2f ms; held in the first frame %llu; %llu reads, %.1f MB once drawing\n",
               mode, r.before.waitMs, (unsigned long long)r.after.made, r.after.made ? double(r.after.makeUs) / 1000.0 / double(r.after.made) : 0.0,
               (unsigned long long)r.after.loaded, r.after.loaded ? double(r.after.loadUs) / 1000.0 / double(r.after.loaded) : 0.0,
               (unsigned long long)r.after.shared, (unsigned long long)r.after.failed, (unsigned long long)r.compiled, (unsigned long long)r.inGame, (unsigned long long)r.disk,
               r.firstMs, (unsigned long long)r.firstSkipped, r.frames, (unsigned long long)r.after.urgent, r.after.worstFrameMs,
               (unsigned long long)r.firstHeld, (unsigned long long)r.reads, double(r.readBytes) / 1048576.0);
        return r;
    };
    auto warmed = [&](const WarmResult& r) { return r.errors <= 0 && r.firstSkipped == 0 && r.frames == 1 && r.after.urgent == 0 && r.after.onDraw == 0 && r.inGame == 0; };
    auto clean = [](const WarmResult& r) { return r.errors <= 0; };

    wipe("*");
    WarmResult off = session("off");
    Check(clean(off), "a session without the warm-up draws everything in the end");
    WarmResult one = session("on");
    Check(clean(one) && one.pixels == off.pixels, "first session with the warm-up: the same pixels");
    Check(one.after.worstFrameMs < 4.0, "a frame waits about 2 ms at most for pipelines workers are making");
    // what a game killed while it wrote the library leaves: the file it was writing, beside the complete one
    const std::string complete = library(), unfinished = complete + ".1.tmp";
    if (!complete.empty()) write(unfinished, { 1, 2, 3 });
    WarmResult two = session("on");
    Check(!complete.empty() && GetFileAttributesA(unfinished.c_str()) == INVALID_FILE_ATTRIBUTES, "a library file a killed game left unfinished is removed by the next session");
    snprintf(d, sizeof d, "%llu recorded", (unsigned long long)two.before.recorded);
    Check(warmed(two) && two.before.recorded >= uint64_t(count), "second session: nothing made, compiled or skipped once the first frame is drawn", d);
    Check(two.after.loaded > 0 && two.after.made == 0 && two.compiled == 0, "second session: every pipeline comes from the saved library");
    Check(two.pixels == off.pixels, "second session: the same pixels");

    // new materials on another map: made from how their shaders were drawn before
    WarmResult other = session("other");
    Check(warmed(other) && other.after.made > 0 && other.pixels == off.pixels, "another map's new materials are foreseen from how their shaders were drawn before");

    // static props' passes: their instanced variants are made ahead too
    const WarmResult models = session("models");
    const WarmResult props = session("props");
    Check(clean(models) && clean(props) && props.pixels == models.pixels, "props drawn instanced: the pixels of the props drawn one by one");
    const WarmResult propsAgain = session("props");
    snprintf(d, sizeof d, "%llu of %d", (unsigned long long)propsAgain.firstHeld, count);
    Check(warmed(propsAgain) && propsAgain.after.made == 0 && propsAgain.firstHeld == uint64_t(count), "the next session draws every prop instanced in its first frame, with pipelines from the library", d);
    Check(propsAgain.pixels == models.pixels, "  the same pixels");

    // a library with one byte changed, one of another card, and one only the driver can refuse
    for (int kind = 0; kind < 3; kind++)
    {
        std::string lib = library();
        auto b = read(lib);
        // header: magic, format, translator, names (4 bytes each), the card (16) and driver (8), blob size, checksum
        const size_t header = 56, sumAt = 48;
        if (b.size() > header + 1000)
        {
            uint32_t n = 0; memcpy(&n, b.data() + 12, 4);
            if (kind == 0) b[b.size() / 2] ^= 0x5A;
            if (kind == 1) b[20] ^= 1;
            if (kind == 2)
            {
                for (size_t i = header + size_t(n) * 16; i < b.size(); i++) b[i] = uint8_t(i * 37);
                uint64_t sum = Sa12Hash(b.data() + header, b.size() - header); memcpy(b.data() + sumAt, &sum, 8);
            }
            write(lib, b);
        }
        else Check(false, "a library was saved");
        WarmResult bad = session("on");
        const char* what[] = { "a damaged library is refused, deleted and made again", "a library of another graphics card is refused and made again", "a library the driver refuses is deleted and made again" };
        // validation reports the driver's refusal as an error of its own
        bool errorsOk = kind == 2 ? bad.errors < 1000 : bad.errors <= 0;
        Check(errorsOk && bad.after.rejected == 1 && bad.after.loaded == 0 && bad.after.made > 0 && bad.firstSkipped == 0 && bad.pixels == off.pixels, what[kind]);
        WarmResult again = session("on");
        Check(warmed(again) && again.after.made == 0 && again.after.rejected == 0 && again.pixels == off.pixels, "  and the next session loads from the new one");
    }
    // a damaged record
    {
        auto b = read(folder + "\\warmup.use");
        if (!b.empty()) { b[b.size() - 5] ^= 1; write(folder + "\\warmup.use", b); }
        WarmResult r = session("on");
        Check(clean(r) && r.before.recorded == 0 && r.pixels == off.pixels, "a damaged record of drawn pipelines is ignored and written again");
        r = session("on");
        Check(warmed(r), "  and the next session is warm");
    }
    // shaders and library gone, 50 ms allowed: the rest goes on in the background
    wipe("*.s5"); wipe("*.lib");
    WarmResult cap = session("cap");
    snprintf(d, sizeof d, "waited %.1f ms, %llu left", cap.before.waitMs, (unsigned long long)cap.before.left);
    Check(clean(cap) && cap.before.waitMs < 80 && cap.before.left > 0 && cap.pixels == off.pixels, "the wait ends at its cap and the background finishes the rest", d);
}
