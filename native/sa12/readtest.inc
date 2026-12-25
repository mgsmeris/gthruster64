// Tests of ReadPixels: the pixels of a noise picture put into a render target, or onto the back buffer, come back unchanged for every
// rectangle, format and stride, also when the target changes between the reads of a frame, as while the game makes a spawn icon (three
// reads of 2 x its size a frame, docs\pixel-reads.md). SA12_BENCH: what such a frame costs. Included by sa12test.cpp.
namespace readtest
{
// BGRA, different for each seed.
inline std::vector<uint8_t> Noise(int w, int h, uint32_t seed)
{
    std::vector<uint8_t> pixels(size_t(w) * h * 4);
    for (uint8_t& p : pixels) { seed = seed * 1664525u + 1013904223u; p = uint8_t(seed >> 24); }
    return pixels;
}

struct Output { const char* name; ImageFormat format; int bytes; int order[4]; };     // order: the BGRA channel of each byte
constexpr Output Outputs[] = { { "BGRA8888", IMAGE_FORMAT_BGRA8888, 4, { 0, 1, 2, 3 } }, { "RGBA8888", IMAGE_FORMAT_RGBA8888, 4, { 2, 1, 0, 3 } }, { "RGB888", IMAGE_FORMAT_RGB888, 3, { 2, 1, 0, 0 } } };

// `r` of the current target, which holds `picture` (w x h), read in one format with `padding` bytes after each row; the bytes that are
// not as they should be, those the read must leave alone included.
inline size_t WrongBytes(IShaderAPI* api, const std::vector<uint8_t>& picture, int w, int h, Rect_t r, const Output& out, int padding)
{
    constexpr uint8_t Untouched = 0xA5;
    const int rows = (std::min)(r.height, h - r.y), columns = (std::min)(r.width, w - r.x);      // what lies outside the target is left out
    const size_t stride = size_t(columns) * out.bytes + padding;
    std::vector<uint8_t> want(stride * rows + 64, Untouched), got = want;
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < columns; x++)
            for (int c = 0; c < out.bytes; c++) want[y * stride + size_t(x) * out.bytes + c] = picture[(size_t(r.y + y) * w + r.x + x) * 4 + out.order[c]];
    api->ReadPixels(&r, nullptr, got.data(), out.format, padding ? int(stride) : 0);
    size_t wrong = 0;
    for (size_t i = 0; i < want.size(); i++) wrong += want[i] != got[i];
    return wrong;
}

inline ShaderAPITextureHandle_t MakeTarget(IShaderAPI* api, int w, int h)
{
    return api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, TEXTURE_CREATE_RENDERTARGET, "read target", "test");
}
inline ShaderAPITextureHandle_t MakePicture(IShaderAPI* api, int w, int h, std::vector<uint8_t>& pixels)
{
    ShaderAPITextureHandle_t t = api->CreateTexture(w, h, 1, IMAGE_FORMAT_BGRA8888, 1, 1, 0, "read picture", "test");
    api->ModifyTexture(t); api->TexImage2D(0, 0, IMAGE_FORMAT_BGRA8888, 0, w, h, IMAGE_FORMAT_BGRA8888, false, pixels.data());
    return t;
}

inline void ReadPixelsTests(IShaderAPI* api, IShaderDevice* dev)
{
    printf("pixels read back\n");
    char d[200];
    // 256 wide: rows of the card's own spacing (256 bytes); 300 wide: with a gap after each
    for (int w : { 256, 300 })
    {
        constexpr int H = 200;
        std::vector<uint8_t> first = Noise(w, H, 1), second = Noise(w, H, 2), third = Noise(w, H, 3);
        ShaderAPITextureHandle_t pictures[3] = { MakePicture(api, w, H, first), MakePicture(api, w, H, second), MakePicture(api, w, H, third) };
        ShaderAPITextureHandle_t target = MakeTarget(api, w, H);
        api->SetRenderTarget(target, SHADER_RENDERTARGET_NONE);
        api->CopyTextureToRenderTargetEx(0, pictures[0], nullptr, nullptr);
        size_t wrong = 0; int reads = 0;
        const Rect_t rects[] = { { 0, 0, w, H }, { 0, 0, 1, 1 }, { w - 1, H - 1, 1, 1 }, { 7, 11, 64, 33 }, { 3, 0, 128, H }, { w - 20, H - 10, 100, 100 } };
        for (const Output& out : Outputs)
            for (const Rect_t& r : rects)
                for (int padding : { 0, 12 }) { wrong += WrongBytes(api, first, w, H, r, out, padding); reads++; }
        snprintf(d, sizeof d, "%d wide: %zu wrong bytes in %d reads", w, wrong, reads);
        Check(wrong == 0, "every rectangle, format and stride reads the target's pixels and nothing else", d);

        // rectangles that begin outside the target read nothing
        uint8_t untouched[4] = { 1, 2, 3, 4 };
        api->ReadPixels(-1, 0, 1, 1, untouched, IMAGE_FORMAT_BGRA8888); api->ReadPixels(w, 0, 1, 1, untouched, IMAGE_FORMAT_BGRA8888);
        Check(untouched[0] == 1 && untouched[1] == 2 && untouched[2] == 3 && untouched[3] == 4, "a rectangle outside the target reads nothing");

        wrong = 0;
        for (int frame = 0; frame < 4; frame++)
        {
            const std::vector<uint8_t>* held[3] = { &first, &second, &third };
            for (int k = 0; k < 3; k++)
            {
                api->ClearBuffers(true, false, false, w, H);
                api->CopyTextureToRenderTargetEx(0, pictures[k], nullptr, nullptr);
                wrong += WrongBytes(api, *held[k], w, H, { 0, 0, w, H }, Outputs[0], 0);
            }
            dev->Present();
        }
        snprintf(d, sizeof d, "%d wide: %zu wrong bytes", w, wrong);
        Check(wrong == 0, "three reads of a target drawn anew between them each see their own picture", d);
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        for (ShaderAPITextureHandle_t t : pictures) api->DeleteTexture(t);
        api->DeleteTexture(target);
    }
    int w = 0, h = 0; dev->GetBackBufferDimensions(w, h);
    std::vector<uint8_t> screen = Noise(w, h, 4);
    ShaderAPITextureHandle_t picture = MakePicture(api, w, h, screen);
    api->CopyTextureToRenderTargetEx(0, picture, nullptr, nullptr);
    size_t wrong = 0;
    for (const Output& out : Outputs) wrong += WrongBytes(api, screen, w, h, { 0, 0, w, h }, out, 0) + WrongBytes(api, screen, w, h, { 5, 9, 101, 77 }, out, 8);
    dev->Present();
    api->DeleteTexture(picture);
    snprintf(d, sizeof d, "%dx%d: %zu wrong bytes", w, h, wrong);
    Check(wrong == 0, "the back buffer reads as the target does", d);
}

inline void ReadPixelsBench(IShaderAPI* api, IShaderDevice* dev)
{
    constexpr int Frames = 1000;
    for (int size : { 128, 256, 512 })
    {
        ShaderAPITextureHandle_t icon = MakeTarget(api, size, size);
        std::vector<uint8_t> pixels(size_t(size) * size * 4);
        std::vector<double> ms;
        LARGE_INTEGER t0, t1, ticks; QueryPerformanceFrequency(&ticks);
        for (int frame = 0; frame < Frames; frame++)
        {
            api->SetRenderTarget(icon, SHADER_RENDERTARGET_NONE);
            QueryPerformanceCounter(&t0);
            for (int k = 0; k < 3; k++) { api->ClearBuffers(true, false, false, size, size); api->ReadPixels(0, 0, size, size, pixels.data(), IMAGE_FORMAT_BGRA8888); }
            QueryPerformanceCounter(&t1);
            ms.push_back(double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(ticks.QuadPart));
            dev->Present();
        }
        api->SetRenderTarget(SHADER_RENDERTARGET_BACKBUFFER, SHADER_RENDERTARGET_DEPTHBUFFER);
        api->DeleteTexture(icon);
        std::sort(ms.begin(), ms.end());
        printf("  bench: three %dx%d ReadPixels in a frame: median %.3f ms, 95%% %.3f ms\n", size, size, ms[Frames / 2], ms[Frames * 95 / 100]);
    }
}
}  // namespace readtest
