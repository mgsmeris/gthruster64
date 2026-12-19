// Tests and benchmark of textures in shared heaps (heaps.h). Included by sa12test.cpp.

struct TestTexture { ShaderAPITextureHandle_t h; int w, n, mips; ImageFormat f; uint8_t c[3]; };

// A texture of one colour, every level uploaded (in DXT the colour is one that 5:6:5 holds).
static TestTexture MakeSolid(IShaderAPI* api, int w, int n, int mips, ImageFormat f, uint32_t colour, bool upload = true)
{
    static std::vector<uint8_t> data;
    TestTexture t{ 0, w, n, mips, f, { uint8_t((colour & 31) << 3), uint8_t((colour >> 5 & 31) << 3), uint8_t((colour >> 10 & 31) << 3) } };
    t.h = api->CreateTexture(w, n, 1, f, mips, 1, 0, "heaps", "test");
    if (!upload || !t.h) return t;
    const bool dxt1 = f == IMAGE_FORMAT_DXT1, dxt5 = f == IMAGE_FORMAT_DXT5;
    const size_t unit = dxt1 ? 8 : dxt5 ? 16 : 4, units = dxt1 || dxt5 ? size_t((w + 3) / 4) * ((n + 3) / 4) : size_t(w) * n;
    data.resize(units * unit);
    uint8_t e[16] = {};
    const uint16_t c565 = uint16_t((t.c[0] >> 3) << 11 | (t.c[1] >> 2) << 5 | (t.c[2] >> 3));
    if (dxt1) { memcpy(e, &c565, 2); memcpy(e + 2, &c565, 2); }
    else if (dxt5) { e[0] = e[1] = 255; memcpy(e + 8, &c565, 2); memcpy(e + 10, &c565, 2); }
    else { memcpy(e, t.c, 3); e[3] = 255; }
    for (size_t i = 0; i < units; i++) memcpy(data.data() + i * unit, e, unit);
    api->ModifyTexture(t.h);
    for (int m = 0; m < mips; m++) api->TexImage2D(m, 0, f, 0, (std::max)(w >> m, 1), (std::max)(n >> m, 1), f, false, data.data());
    return t;
}

static void HeapTests(IShaderAPI* api, IShaderDevice* dev)
{
    printf("textures in shared heaps\n");
    char d[256];
    ShaderAPITextureHandle_t rt = api->CreateTexture(16, 16, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "heaps rt", "test");
    static uint8_t px[16 * 16 * 4];
    auto show = [&](ShaderAPITextureHandle_t h)
    {
        api->SetRenderTarget(rt, SHADER_RENDERTARGET_NONE);
        api->ClearColor4ub(255, 0, 255, 255); api->ClearBuffers(true, false, false, 16, 16);
        api->CopyTextureToRenderTargetEx(0, h, nullptr, nullptr);
        memset(px, 77, sizeof px);
        api->ReadPixels(0, 0, 16, 16, px, IMAGE_FORMAT_RGBA8888);
    };
    auto count = [&](int r, int g, int b) { int n = 0; for (int i = 0; i < 256; i++) n += abs(px[i * 4] - r) <= 8 && abs(px[i * 4 + 1] - g) <= 8 && abs(px[i * 4 + 2] - b) <= 8; return n; };
    uint64_t start[7], now[7];
    for (int k = 0; k < 4; k++) dev->Present();
    Sa12TextureHeaps(start);

    // textures come and go; each one left shows its own colour, so no two ever shared memory
    uint32_t seed = 12345; auto rnd = [&](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; };
    static const int sizes[] = { 4, 16, 32, 64, 128, 256, 512, 1024 };
    static const ImageFormat formats[] = { IMAGE_FORMAT_RGBA8888, IMAGE_FORMAT_DXT1, IMAGE_FORMAT_DXT5 };
    std::vector<TestTexture> live;
    auto add = [&] {
        int w = sizes[rnd(8)], n = sizes[rnd(8)], mips = 1;
        if (rnd(3)) for (int s = (std::max)(w, n); s > 1; s >>= 1) mips++;
        live.push_back(MakeSolid(api, w, n, mips, formats[rnd(3)], rnd(32768)));
    };
    double worst = 1; uint64_t peak = 0;
    for (int frame = 0; frame < 40; frame++)
    {
        for (int k = 0; k < 40 && live.size() > 100; k++) { size_t i = rnd(uint32_t(live.size())); api->DeleteTexture(live[i].h); live[i] = live.back(); live.pop_back(); }
        for (int k = 0; k < 40; k++) add();
        dev->Present();
        Sa12TextureHeaps(now);
        if (frame > 10) { worst = (std::min)(worst, double(now[2]) / double(now[1])); peak = (std::max)(peak, now[1]); }
    }
    int wrong = 0;
    for (auto& t : live) { show(t.h); if (count(t.c[0], t.c[1], t.c[2]) != 256) wrong++; }
    snprintf(d, sizeof d, "%zu textures, %d wrong; %llu MB in %llu heaps at most, %.0f%% of it used at worst, %llu heaps made (%llu ahead), %llu released", live.size(), wrong,
             (unsigned long long)(peak >> 20), (unsigned long long)now[0], worst * 100, (unsigned long long)now[4], (unsigned long long)now[5], (unsigned long long)now[6]);
    Check(wrong == 0 && now[3] > start[3], "textures keep their pixels while others come and go", d);

    // a deleted texture's memory is in use until the GPU is past the frame
    uint64_t before[7], same[7];
    Sa12TextureHeaps(before);
    for (auto& t : live) api->DeleteTexture(t.h);
    Sa12TextureHeaps(same);
    for (int k = 0; k < 4; k++) dev->Present();
    Sa12TextureHeaps(now);
    snprintf(d, sizeof d, "%llu textures before, %llu after deleting them, %llu after the frames; %llu heaps left", (unsigned long long)before[3], (unsigned long long)same[3],
             (unsigned long long)now[3], (unsigned long long)now[0]);
    Check(same[3] == before[3] && now[3] == start[3] && now[2] == start[2] && now[0] <= start[0] + 2, "the memory of deleted textures comes back once the GPU is past them, empty heaps are released", d);

    // a long session: 1,500 textures, 400 of them replaced 40 times, leave few holes
    {
        std::vector<ShaderAPITextureHandle_t> many;
        auto make = [&] { int w = sizes[rnd(8)], n = sizes[rnd(8)]; return api->CreateTexture(w, n, 1, formats[1 + rnd(2)], 1 + int(rnd(4)), 1, 0, "many", "test"); };
        for (int k = 0; k < 1500; k++) many.push_back(make());
        uint64_t full[7]; Sa12TextureHeaps(full);
        for (int round = 0; round < 40; round++)
        {
            for (int k = 0; k < 400; k++) { auto& h = many[rnd(1500)]; api->DeleteTexture(h); h = 0; h = make(); }
            for (int k = 0; k < 3; k++) dev->Present();
        }
        Sa12TextureHeaps(now);
        for (auto h : many) api->DeleteTexture(h);
        for (int k = 0; k < 4; k++) dev->Present();
        snprintf(d, sizeof d, "%llu MB used of %llu MB at first, %llu of %llu MB after 16,000 replacements", (unsigned long long)(full[2] >> 20), (unsigned long long)(full[1] >> 20),
                 (unsigned long long)(now[2] >> 20), (unsigned long long)(now[1] >> 20));
        Check(now[2] * 2 > now[1], "shared heaps stay more than half used", d);
    }

    // memory used before: what was not uploaded reads as zero, as in a texture with memory of its own
    std::vector<ShaderAPITextureHandle_t> old;
    for (int k = 0; k < 30; k++) for (int s : { 64, 512 }) old.push_back(MakeSolid(api, s, s, 1, IMAGE_FORMAT_RGBA8888, 32767).h);
    for (auto h : old) api->DeleteTexture(h);
    for (int k = 0; k < 4; k++) dev->Present();
    static uint8_t green[32 * 32 * 4];
    for (int i = 0; i < 32 * 32; i++) { green[i * 4 + 1] = 248; green[i * 4 + 3] = 255; }
    int zeros = 0, part = 0, rest = 0, lock = 0, made = 0;
    for (int s : { 64, 512 })
    {
        ShaderAPITextureHandle_t none = MakeSolid(api, s, s, 1, IMAGE_FORMAT_RGBA8888, 0, false).h, some = MakeSolid(api, s, s, 1, IMAGE_FORMAT_RGBA8888, 0, false).h,
                                 locked = MakeSolid(api, s, s, 1, IMAGE_FORMAT_RGBA8888, 0, false).h;
        show(none); zeros += count(0, 0, 0);
        api->ModifyTexture(some);
        for (int y = 0; y < s / 2; y += 32) for (int x = 0; x < s / 2; x += 32) api->TexSubImage2D(0, 0, x, y, 0, 32, 32, IMAGE_FORMAT_RGBA8888, 0, false, green);
        show(some); part += count(0, 248, 0); rest += count(0, 0, 0);
        api->ModifyTexture(locked);
        CPixelWriter w;
        if (api->TexLock(0, 0, 0, 0, s / 2, s, w))
        {
            for (int y = 0; y < s; y++) { w.Seek(0, y); for (int x = 0; x < s / 2; x++) w.WritePixel(0, 248, 0, 255); }
            api->TexUnlock();
        }
        show(locked); lock += count(0, 0, 0);
        for (auto h : { none, some, locked }) { made += h != 0; api->DeleteTexture(h); }
    }
    snprintf(d, sizeof d, "never uploaded: %d of 512 zero; a quarter uploaded: %d green, %d zero; half locked: %d zero", zeros, part, rest, lock);
    Check(made == 6 && zeros == 512 && part >= 98 && part <= 128 && rest >= 350 && lock >= 210 && lock <= 256, "reused texture memory reads as zero where nothing was uploaded", d);

    api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
    api->DeleteTexture(rt);
    for (int k = 0; k < 4; k++) dev->Present();
    char first[300]; int errs = Sa12DebugErrors(first, sizeof first);
    snprintf(d, sizeof d, "%d messages%s%.180s", errs, errs > 0 ? ": " : "", errs > 0 ? first : "");
    Check(errs == 0, "D3D12 validation layer: no errors with shared heaps", d);
}

// SA12_BENCH: the textures of a server load (props, players, small decals), with and without the heaps.
static void HeapBench(IShaderAPI* api, IShaderDevice* dev)
{
    struct Kind { int w, h, mips; ImageFormat f; int share; };
    static const Kind kinds[] = { { 512, 512, 10, IMAGE_FORMAT_DXT5, 22 }, { 512, 512, 10, IMAGE_FORMAT_DXT1, 22 }, { 1024, 1024, 11, IMAGE_FORMAT_DXT1, 12 }, { 1024, 1024, 11, IMAGE_FORMAT_DXT5, 6 },
        { 256, 256, 9, IMAGE_FORMAT_DXT1, 14 }, { 256, 256, 9, IMAGE_FORMAT_DXT5, 8 }, { 128, 128, 8, IMAGE_FORMAT_DXT5, 6 }, { 64, 64, 7, IMAGE_FORMAT_RGBA8888, 4 }, { 32, 32, 1, IMAGE_FORMAT_RGBA8888, 3 },
        { 2048, 2048, 12, IMAGE_FORMAT_DXT5, 2 }, { 512, 512, 1, IMAGE_FORMAT_RGBA8888, 1 } };
    std::vector<const Kind*> bag;
    for (auto& k : kinds) for (int i = 0; i < k.share; i++) bag.push_back(&k);
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    for (int upload = 0; upload < 2; upload++)
        for (int round = 0; round < 6; round++)
        {
            bool on = round & 1;
            Sa12SetSwitches(true, true, on);
            uint32_t seed = 99; std::vector<ShaderAPITextureHandle_t> all;
            double total = 0, worst = 0, frames = 0;
            uint64_t a[7], b[7]; Sa12TextureHeaps(a);
            for (int i = 0; i < 4000; i++)
            {
                seed = seed * 1664525u + 1013904223u;
                const Kind& k = *bag[(seed >> 8) % bag.size()];
                LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
                ShaderAPITextureHandle_t h = upload ? MakeSolid(api, k.w, k.h, k.mips, k.f, seed >> 12).h : api->CreateTexture(k.w, k.h, 1, k.f, k.mips, 1, 0, "bench", "test");
                QueryPerformanceCounter(&t1);
                double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
                total += ms; worst = (std::max)(worst, ms);
                all.push_back(h);
                if (i % 100 == 99) { QueryPerformanceCounter(&t0); dev->Present(); QueryPerformanceCounter(&t1); frames += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart); }
            }
            Sa12TextureHeaps(b);
            printf("  bench: 4,000 textures %s, shared heaps %s: %.0f ms (worst one %.2f ms), 40 presents %.0f ms", upload ? "made and uploaded" : "made", on ? "on " : "off", total, worst, frames);
            if (on) printf("; %llu MB used of %llu MB in %llu heaps, %llu of them made ahead", (unsigned long long)(b[2] >> 20), (unsigned long long)(b[1] >> 20), (unsigned long long)b[0], (unsigned long long)(b[5] - a[5]));
            printf("\n");
            for (auto h : all) api->DeleteTexture(h);
            for (int k = 0; k < 4; k++) dev->Present();
        }
    Sa12SetSwitches(true, true, true);
}
