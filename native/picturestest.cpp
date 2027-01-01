// Offline test of pictures.h with its decoders, scaling and store: picturestest.exe <work folder> [folder with more pictures]
// The installed resources.dll makes the pixels of a material's texture from picture files, first with its own code, then
// with the rewrite installed and an empty store, then from the store. Every byte has to be the same each time, for whole
// files, damaged ones, and textures that keep their size. The game's file system and texture are stood in for here.
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "pictures.h"
#include "picturestestjpeg.h"

static int g_fail;
static void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static const std::wstring Game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
using Bytes = std::vector<uint8_t>;

static double Milliseconds(std::chrono::steady_clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

// ---- the game around resources.dll --------------------------------------------------------------

// IFileSystem as 2850 uses it, through its IBaseFileSystem part at +8: one file, whatever the name.
struct FakeFiles
{
    void* unused = nullptr;
    const void* const* slots;
    const void* table[8] = {};
    const Bytes* file = nullptr;

    static FakeFiles& Of(void* base) { return *reinterpret_cast<FakeFiles*>(static_cast<char*>(base) - offsetof(FakeFiles, slots)); }
    static int Read(void* self, void* to, int n, void*) { memcpy(to, Of(self).file->data(), static_cast<size_t>(n)); return n; }
    static void* Open(void* self, const char*, const char*, const char*) { return Of(self).file ? self : nullptr; }
    static void Close(void*, void*) {}
    static unsigned SizeOfFile(void* self, void*) { return static_cast<unsigned>(Of(self).file->size()); }
    FakeFiles()
    {
        table[0] = reinterpret_cast<const void*>(&Read);
        table[2] = reinterpret_cast<const void*>(&Open);
        table[3] = reinterpret_cast<const void*>(&Close);
        table[7] = reinterpret_cast<const void*>(&SizeOfFile);
        slots = table;
    }
};

// IMaterialSystemHardwareConfig: only whether a texture may have any size.
struct FakeHardware
{
    const void* const* slots;
    const void* table[pictures::SlotAnySize / 8 + 1] = {};
    static inline bool anySize;
    FakeHardware()
    {
        table[pictures::SlotAnySize / 8] = reinterpret_cast<const void*>(+[](const void*) { return anySize; });
        slots = table;
    }
};

// IVTFTexture in BGRA8888 with all smaller sizes, as 2DF0 fills it.
struct FakeTexture
{
    const void* const* slots;
    const void* table[48] = {};
    std::vector<picturestore::Size> sizes;
    std::vector<size_t> starts;
    Bytes pixels;

    static FakeTexture& Of(void* self) { return *static_cast<FakeTexture*>(self); }
    static void* All(void* self) { return Of(self).pixels.data(); }
    static int Format(void*) { return 12; }
    static int Count(void* self) { return static_cast<int>(Of(self).sizes.size()); }
    static int RowSize(void* self, int level) { return static_cast<int>(Of(self).sizes[static_cast<size_t>(level)].width * 4); }
    static void Dimensions(void* self, int level, int* width, int* height, int* depth)
    {
        const picturestore::Size& s = Of(self).sizes[static_cast<size_t>(level)];
        *width = static_cast<int>(s.width); *height = static_cast<int>(s.height); *depth = 1;
    }
    static int Total(void* self) { return static_cast<int>(Of(self).pixels.size()); }
    static void* One(void* self, int, int, int level) { return Of(self).pixels.data() + Of(self).starts[static_cast<size_t>(level)]; }

    explicit FakeTexture(picturestore::Size full)
    {
        table[0x88 / 8] = reinterpret_cast<const void*>(&Count);
        table[0x90 / 8] = reinterpret_cast<const void*>(&RowSize);
        table[0xA0 / 8] = reinterpret_cast<const void*>(&Format);
        table[0x100 / 8] = reinterpret_cast<const void*>(&Dimensions);
        table[0x120 / 8] = reinterpret_cast<const void*>(&Total);
        table[0x130 / 8] = reinterpret_cast<const void*>(&One);
        table[0x138 / 8] = reinterpret_cast<const void*>(&All);
        slots = table;
        size_t at = 0;
        for (picturestore::Size s = full;; s = { (std::max)(1u, s.width / 2), (std::max)(1u, s.height / 2) })
        {
            sizes.push_back(s);
            starts.push_back(at);
            at += s.Bytes();
            if (s.width == 1 && s.height == 1) break;
        }
        pixels.resize(at);
    }
};

static unsigned char* g_resources;
static FakeFiles g_files;

struct Result
{
    bool good = false;
    uint32_t fields[5] = {};                                               // file type, bits, width, height of the texture, ... of the picture
    Bytes pixels;
    double ms = 0;
    bool operator==(const Result& o) const { return good == o.good && std::equal(fields, fields + 5, o.fields) && pixels == o.pixels; }
};

// What Material("x.png") does with the file: CImage as 1F00 makes it, 2850, then 2DF0. `onlyLoad`: as reading one colour does.
static Result MakeMaterial(const Bytes& file, bool keepPowerOfTwo = false, bool onlyLoad = false)
{
    alignas(16) char image[0x88] = {};
    new (image + 0x10) std::string("a.png");
    new (image + 0x30) std::string();
    *reinterpret_cast<int*>(image + 0x58) = -1;
    image[0x70] = keepPowerOfTwo;
    g_files.file = &file;
    Result r;
    const auto began = std::chrono::steady_clock::now();
    r.good = reinterpret_cast<bool (*)(void*)>(g_resources + pictures::LoadSite.rva)(image);
    r.ms = Milliseconds(began);
    const uint32_t* const size = reinterpret_cast<const uint32_t*>(image + 0x60);
    r.fields[0] = *reinterpret_cast<const uint32_t*>(image + 0x58);
    std::copy_n(size, 4, r.fields + 1);
    if (r.good && onlyLoad)
    {
        reinterpret_cast<pictures::DropFn*>(g_resources + pictures::RvaDrop)(pictures::Bits(image));
        pictures::Bits(image) = nullptr;
    }
    else if (r.good)
    {
        FakeTexture texture({ size[0], size[1] });
        const auto regenerate = std::chrono::steady_clock::now();
        reinterpret_cast<void (*)(void*, void*, void*)>(g_resources + pictures::RegenerateSite.rva)(image, nullptr, &texture);
        r.ms += Milliseconds(regenerate);
        r.pixels = std::move(texture.pixels);
        if (pictures::Bits(image)) { printf("  the picture was not let go\n"); g_fail++; }
    }
    reinterpret_cast<std::string*>(image + 0x10)->~basic_string();
    reinterpret_cast<std::string*>(image + 0x30)->~basic_string();
    return r;
}

// ---- files ----------------------------------------------------------------------------------------

struct File { std::string name; Bytes bytes; };

static Bytes ReadWhole(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

static std::vector<File> Collect(const std::filesystem::path& folder, size_t most)
{
    std::vector<File> files;
    std::error_code ignored;
    for (auto at = std::filesystem::recursive_directory_iterator(folder, std::filesystem::directory_options::skip_permission_denied, ignored);
         at != std::filesystem::recursive_directory_iterator() && files.size() < most; at.increment(ignored))
    {
        const std::wstring extension = at->path().extension().wstring();
        if (extension != L".png" && extension != L".jpg" && extension != L".jpeg") continue;
        Bytes bytes = ReadWhole(at->path());
        if (bytes.empty() || bytes.size() > 16u << 20) continue;
        files.push_back({ at->path().filename().string(), std::move(bytes) });
    }
    return files;
}

static void PutBigEndian(uint8_t* p, uint32_t v) { v = _byteswap_ulong(v); memcpy(p, &v, 4); }

static void AddChunk(Bytes& file, const char* type, const Bytes& body)
{
    const size_t at = file.size();
    file.resize(at + 12 + body.size());
    PutBigEndian(&file[at], static_cast<uint32_t>(body.size()));
    memcpy(&file[at + 4], type, 4);
    std::copy(body.begin(), body.end(), file.begin() + static_cast<ptrdiff_t>(at) + 8);
    PutBigEndian(&file[at + 8 + body.size()], pngfast::Crc32(&file[at + 4], body.size() + 4));
}

// A PNG of random rows with every filter, in stored deflate blocks. `extra`: chunks before the pixels.
static Bytes MakePng(uint32_t width, uint32_t height, uint8_t colour, unsigned seed, const std::vector<std::pair<const char*, Bytes>>& extra = {}, uint32_t adlerError = 0)
{
    std::mt19937 random(seed);
    const size_t channels = colour == 2 ? 3 : 4;
    Bytes raw;
    for (uint32_t y = 0; y < height; y++)
    {
        raw.push_back(static_cast<uint8_t>((y + seed) % 5));
        for (size_t x = 0; x < width * channels; x++) raw.push_back(static_cast<uint8_t>(random() >> (x % 3 ? 24 : 29)));
    }
    Bytes stream = { 0x78, 0x01 };
    for (size_t at = 0; at < raw.size();)
    {
        const size_t n = (std::min)(raw.size() - at, size_t(1 + random() % 65535));
        const uint8_t head[5] = { at + n == raw.size(), static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8), static_cast<uint8_t>(~n), static_cast<uint8_t>(~n >> 8) };
        stream.insert(stream.end(), head, head + 5);
        stream.insert(stream.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + n));
        at += n;
    }
    pngfast::Adler32 adler;
    adler.Add(raw.data(), raw.size());
    stream.resize(stream.size() + 4);
    PutBigEndian(&stream[stream.size() - 4], adler.Value() + adlerError);

    Bytes file = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    Bytes header(13);
    PutBigEndian(&header[0], width);
    PutBigEndian(&header[4], height);
    header[8] = 8;
    header[9] = colour;
    AddChunk(file, "IHDR", header);
    for (const auto& [type, body] : extra) AddChunk(file, type, body);
    const size_t split = stream.size() / 3;
    AddChunk(file, "IDAT", Bytes(stream.begin(), stream.begin() + static_cast<ptrdiff_t>(split)));
    AddChunk(file, "IDAT", Bytes(stream.begin() + static_cast<ptrdiff_t>(split), stream.end()));
    AddChunk(file, "IEND", {});
    return file;
}

// The same file with one to three random bytes changed; for most the CRC of the chunk is made right again, so the change
// gets as far as the decompressor.
static Bytes Damage(const Bytes& whole, std::mt19937& random)
{
    Bytes file = whole;
    if (random() % 8 == 0) { file.resize(random() % file.size() + 1); return file; }
    for (unsigned n = random() % 3 + 1; n; n--) file[random() % file.size()] = static_cast<uint8_t>(random());
    if (random() % 4 && file.size() > 8 && file[0] == 0x89)
        for (size_t at = 8; file.size() - at >= 12;)
        {
            const uint32_t n = pngfast::BigEndian32(&file[at]);
            if (n > file.size() - at - 12) break;
            PutBigEndian(&file[at + 8 + n], pngfast::Crc32(&file[at + 4], size_t(n) + 4));
            at += size_t(n) + 12;
        }
    return file;
}

// ---- the parts --------------------------------------------------------------------------------------

static std::vector<Result> MakeAll(const std::vector<File>& files)
{
    std::vector<Result> results;
    for (const File& f : files) results.push_back(MakeMaterial(f.bytes));
    return results;
}

static bool Same(const std::vector<File>& files, const std::vector<Result>& shipped, const std::vector<Result>& ours)
{
    size_t wrong = 0;
    for (size_t i = 0; i < files.size(); i++)
        if (!(shipped[i] == ours[i]) && wrong++ < 5)
            printf("  %s: %s, %zu bytes shipped, %s, %zu bytes now\n", files[i].name.c_str(), shipped[i].good ? "loaded" : "failed", shipped[i].pixels.size(),
                   ours[i].good ? "loaded" : "failed", ours[i].pixels.size());
    return !wrong;
}

static double Total(const std::vector<Result>& results)
{
    double ms = 0;
    for (const Result& r : results) ms += r.ms;
    return ms;
}

static void WaitForStore()
{
    while (!pictures::g_store->Idle()) Sleep(5);
}

static void CloseStore()
{
    delete pictures::g_store;
    pictures::g_store = nullptr;
}

// Opening a file without buffering makes Windows give up what it has cached of it.
static void ForgetCachedFiles(const std::filesystem::path& folder)
{
    for (const auto& f : std::filesystem::directory_iterator(folder))
        picturestore::Handle(CreateFileW(f.path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
}

static std::string Install(const std::filesystem::path& folder, picturestore::Limits limits = {})
{
    const char* const why = pictures::Install(g_resources, folder.wstring() + L"\\", limits);
    return why ? why : "";
}

static std::vector<File> OddFiles()
{
    std::vector<File> files;
    unsigned seed = 1;
    for (const uint8_t colour : { uint8_t(2), uint8_t(6) })
        for (const auto& [w, h] : { std::pair(1u, 1u), { 1u, 70u }, { 2u, 3u }, { 3u, 2u }, { 5u, 9u }, { 31u, 33u }, { 64u, 64u }, { 255u, 100u }, { 640u, 481u } })
            for (int n = 0; n < 5; n++) files.push_back({ "made " + std::to_string(w) + "x" + std::to_string(h), MakePng(w, h, colour, seed++) });
    const auto with = [&](const char* name, std::vector<std::pair<const char*, Bytes>> extra, uint32_t adlerError = 0) {
        for (const uint8_t colour : { uint8_t(2), uint8_t(6) }) files.push_back({ name, MakePng(90, 61, colour, seed++, extra, adlerError) });
    };
    with("gamma 1/2.2", { { "gAMA", { 0, 0, 0xB1, 0x8F } } });
    with("gamma 1", { { "gAMA", { 0, 1, 0x86, 0xA0 } } });
    with("gamma 1/1.8", { { "gAMA", { 0, 0, 0xD9, 0x04 } } });
    with("sRGB", { { "sRGB", { 0 } } });
    with("sRGB and another gamma", { { "sRGB", { 0 } }, { "gAMA", { 0, 1, 0x86, 0xA0 } } });
    with("two gammas", { { "gAMA", { 0, 0, 0xB1, 0x8F } }, { "gAMA", { 0, 1, 0x86, 0xA0 } } });
    with("chromaticities", { { "cHRM", { 0, 0, 0x7A, 0x26, 0, 0, 0x80, 0x84, 0, 0, 0xFA, 0, 0, 0, 0x80, 0xE8, 0, 0, 0x75, 0x30, 0, 0, 0xEA, 0x60, 0, 0, 0x3A, 0x98, 0, 0, 0x17, 0x70 } } });
    with("a broken profile", { { "iCCP", { 'x', 0, 0, 1, 2, 3 } } });
    with("text and size", { { "tEXt", { 'a', 0, 'b' } }, { "pHYs", { 0, 0, 0x0B, 0x13, 0, 0, 0x0B, 0x13, 1 } }, { "tIME", { 7, 0xE9, 1, 1, 1, 1, 1 } } });
    with("transparent colour", { { "tRNS", { 0, 1, 0, 2, 0, 3 } } });
    with("background", { { "bKGD", { 0, 1, 0, 2, 0, 3 } } });
    with("significant bits", { { "sBIT", { 5, 6, 5, 8 } } });
    with("an unknown chunk", { { "abCd", { 1 } } });
    with("an unknown needed chunk", { { "ABCD", { 1 } } });
    with("a wrong check sum", {}, 1);
    return files;
}

static std::vector<File> OddJpegs()
{
    std::vector<File> files;
    unsigned seed = 1;
    const auto add = [&](const std::string& name, const testjpeg::Kind& kind) { files.push_back({ name, testjpeg::Encoder::Make(kind, seed++) }); };
    using Sampling = std::vector<std::pair<int, int>>;
    const std::pair<const char*, Sampling> samplings[] = { { "444", { { 1, 1 }, { 1, 1 }, { 1, 1 } } }, { "422", { { 2, 1 }, { 1, 1 }, { 1, 1 } } },
                                                           { "420", { { 2, 2 }, { 1, 1 }, { 1, 1 } } }, { "440", { { 1, 2 }, { 1, 1 }, { 1, 1 } } },
                                                           { "411", { { 4, 1 }, { 1, 1 }, { 1, 1 } } }, { "mixed", { { 2, 2 }, { 2, 1 }, { 1, 2 } } },
                                                           { "narrow grey", { { 1, 1 }, { 2, 1 }, { 2, 1 } } }, { "low grey", { { 2, 1 }, { 1, 2 }, { 1, 2 } } },
                                                           { "grey", { { 1, 1 } } }, { "grey 2x2", { { 2, 2 } } } };
    for (const auto& [name, sampling] : samplings)
        for (const auto& [w, h] : { std::pair(1u, 1u), { 7u, 50u }, { 33u, 17u }, { 130u, 97u }, { 256u, 256u }, { 641u, 363u } })
            for (const bool progressive : { false, true })
            {
                testjpeg::Kind kind = { w, h, sampling, progressive };
                const std::string text = std::string("jpeg ") + name + (progressive ? " progressive " : " ") + std::to_string(w) + "x" + std::to_string(h);
                add(text, kind);
                kind.largest = 1000;                                       // sums beyond what the samples can hold
                add(text + " large values", kind);
                kind.largest = 200;
                kind.interleaved = false;
                kind.restart = 1 + seed % 23;
                add(text + " restarts", kind);
                kind.interleaved = true;
                add(text + " restarts, one scan", kind);
            }
    testjpeg::Kind kind = { 200, 120, samplings[2].second, true };
    kind.lastBits = false;
    add("jpeg without the last bits", kind);
    kind.progressive = false;
    for (const std::vector<uint8_t>& ids : { std::vector<uint8_t>{ 1, 2, 3 }, { 0, 1, 2 }, { 'R', 'G', 'B' }, { 'r', 'g', 'b' }, { 1, 0x22, 0x23 }, { 9, 5, 7 } })
        for (const bool jfif : { false, true })
            for (const int adobe : { -1, 0, 1, 2 })
            {
                kind.ids = ids;
                kind.jfif = jfif;
                kind.adobe = adobe;
                add("jpeg with other colours", kind);
            }
    return files;
}

static void TestEqual(const std::vector<File>& files, const std::filesystem::path& folder, const char* name)
{
    const std::vector<Result> shipped = MakeAll(files);
    printf("%s: %zu files, %zu of them pictures\n", name, files.size(), static_cast<size_t>(std::count_if(shipped.begin(), shipped.end(), [](const Result& r) { return r.good; })));
    const std::string why = Install(folder);
    if (!why.empty()) { printf("  %s\n", why.c_str()); g_fail++; return; }
    WaitForStore();
    const pictures::Statistics& s = pictures::g_statistics;
    const uint64_t pngsBefore = s.fastPng, jpegsBefore = s.fastJpeg, storedBefore = s.stored;
    const std::vector<Result> first = MakeAll(files);
    const uint64_t pngs = s.fastPng - pngsBefore, jpegs = s.fastJpeg - jpegsBefore;
    Check(Same(files, shipped, first), "the first time, every byte as the game makes it");
    WaitForStore();
    const std::vector<Result> second = MakeAll(files);
    Check(Same(files, shipped, second), "the second time as well");
    printf("  ms: shipped %.1f, first time %.1f (%llu PNG and %llu JPEG decoded here), second %.1f (%llu from the store)\n",
           Total(shipped), Total(first), pngs, jpegs, Total(second), s.stored - storedBefore);
    Check(!pictures::Remove(), "removed");
    CloseStore();
}

static void TestTimes(const std::vector<File>& files, const std::filesystem::path& folder)
{
    printf("one picture at a time, best of 5, ms\n");
    const auto best = [&files](const std::function<void()>& before) {
        std::vector<double> times(files.size(), 1e9);
        for (int round = 0; round < 5; round++)
            for (size_t i = 0; i < files.size(); i++)
            {
                if (before) before();
                times[i] = (std::min)(times[i], MakeMaterial(files[i].bytes).ms);
            }
        return times;
    };
    const std::vector<double> shipped = best(nullptr);
    picturestore::Limits none;
    none.total = 0;
    Install(folder, none);
    WaitForStore();
    const std::vector<double> first = best(nullptr);
    pictures::Remove();
    CloseStore();
    Install(folder);
    WaitForStore();
    MakeAll(files);
    WaitForStore();
    const std::vector<double> cached = best(nullptr);
    const std::vector<double> uncached = best([&folder] { ForgetCachedFiles(folder); });
    printf("  %-44s %8s %8s %8s %8s\n", "", "shipped", "first", "stored", "not cached");
    for (size_t i = 0; i < files.size(); i++) printf("  %-44.44s %8.1f %8.1f %8.1f %8.1f\n", files[i].name.c_str(), shipped[i], first[i], cached[i], uncached[i]);
    pictures::Remove();
    CloseStore();
}

static void TestStore(const File& file, const std::filesystem::path& folder)
{
    printf("the store\n");
    const Result shipped = MakeMaterial(file.bytes), alone = MakeMaterial(file.bytes, false, true);
    FakeHardware::anySize = true;
    const Result anySize = MakeMaterial(file.bytes), powerOfTwo = MakeMaterial(file.bytes, true);
    FakeHardware::anySize = false;
    Check(Install(folder).empty(), "installed");
    WaitForStore();
    const pictures::Statistics& s = pictures::g_statistics;
    const auto entries = [&folder] {
        std::vector<std::filesystem::path> found;
        for (const auto& f : std::filesystem::directory_iterator(folder)) found.push_back(f.path());
        return found;
    };
    Check(MakeMaterial(file.bytes, false, true) == alone && (WaitForStore(), entries().empty()), "a picture of which only one colour is read is not kept");
    Check(MakeMaterial(file.bytes) == shipped && (WaitForStore(), entries().size() == 1), "a picture is kept");
    uint64_t before = s.stored;
    FakeHardware::anySize = true;
    Check(MakeMaterial(file.bytes) == anySize && s.stored == before, "a card that takes any size gets a picture of its own");
    Check(MakeMaterial(file.bytes, true) == powerOfTwo && s.stored == before + 1, "but shares the ones that are always a power of two");
    WaitForStore();
    Check(MakeMaterial(file.bytes) == anySize && s.stored == before + 2 && entries().size() == 2, "and finds its own again");
    FakeHardware::anySize = false;
    before = s.stored;
    Check(MakeMaterial(file.bytes, false, true) == alone && s.stored == before + 1, "reading one colour uses the store");

    _mm_setcsr(_mm_getcsr() | 0x6000);
    MakeMaterial(file.bytes);
    _mm_setcsr(_mm_getcsr() & ~0x6000u);
    Check(s.stored == before + 1, "another rounding mode is another picture");
    WaitForStore();
    pictures::Remove();
    CloseStore();

    for (const std::filesystem::path& path : entries()) std::filesystem::remove(path);
    const auto makeTwice = [&] {                                           // in a new session; how often the store answered
        Install(folder);
        WaitForStore();
        const uint64_t answered = s.stored;
        bool same = MakeMaterial(file.bytes) == shipped;
        const uint64_t atOnce = s.stored - answered;
        WaitForStore();
        same = MakeMaterial(file.bytes) == shipped && same;
        WaitForStore();
        const uint64_t both = s.stored - answered;
        pictures::Remove();
        CloseStore();
        return same && !atOnce && both == 1;
    };
    Check(makeTwice() && entries().size() == 1, "one entry for the tests of damage");
    const std::filesystem::path entry = entries().front();
    const Bytes whole = ReadWhole(entry);
    const auto replace = [&entry](const Bytes& bytes, size_t n) { std::ofstream(entry, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(n)); };
    bool good = true;
    for (const size_t at : { size_t(3), size_t(60), picturestore::PixelsAt + 5 })
    {
        Bytes damaged = whole;
        damaged[at] ^= 1;
        replace(damaged, damaged.size());
        good = makeTwice() && good;
    }
    for (const size_t n : { size_t(0), size_t(100), picturestore::PixelsAt + 1000 })
    {
        replace(whole, n);
        good = makeTwice() && good;
    }
    Check(good, "an entry with a damaged header or full picture, or cut short, is not used and written anew");
    Bytes damaged = whole;
    damaged.back() ^= 1;
    replace(damaged, damaged.size());
    Install(folder);
    WaitForStore();
    before = s.stored;
    Check(MakeMaterial(file.bytes) == shipped && s.stored == before + 1, "with a damaged smaller size the shipped code makes those");
    WaitForStore();
    Check(entries().empty(), "and the entry is deleted");
    pictures::Remove();
    CloseStore();
}

static void TestLimit(const std::filesystem::path& folder)
{
    printf("the limit\n");
    std::vector<File> files;
    for (unsigned i = 0; i < 6; i++) files.push_back({ "made", MakePng(1000, 1000, 2, 100 + i) });
    const std::vector<Result> shipped = MakeAll(files);
    picturestore::Limits limits;
    limits.total = 17u << 20;                                              // three of 5.6 MB
    Install(folder, limits);
    WaitForStore();
    for (const File& f : files) { MakeMaterial(f.bytes); WaitForStore(); Sleep(20); }
    const picturestore::Store::Contents contents = pictures::g_store->Count();
    Check(contents.pictures == 3 && contents.bytes <= limits.total, "the oldest entries make room");
    const uint64_t before = pictures::g_statistics.stored;
    MakeMaterial(files[3].bytes);
    WaitForStore();
    Sleep(20);
    MakeMaterial(files[0].bytes);
    WaitForStore();
    Check(MakeMaterial(files[3].bytes) == shipped[3] && pictures::g_statistics.stored == before + 2, "one that was used again stays");
    pictures::Remove();
    CloseStore();
    Install(folder, limits);
    WaitForStore();
    Check(pictures::g_store->Count().pictures == 3, "a later session finds the same entries");
    pictures::Remove();
    CloseStore();
}

// The pixels of a file by the decoders here, without the shipped code around them. Empty when they refuse it.
static Bytes DecodeAlone(const Bytes& file)
{
    Bytes pixels;
    picturescale::TriangleFilter filter = pictures::Triangle();
    const auto enlarger = std::make_shared<picturescale::Enlarger>();
    const auto prepare = [&](uint32_t width, uint32_t height) {
        const picturestore::Size size = { width, height };
        pixels.resize(size.Bytes());
        return enlarger->Prepare(g_resources, filter, size, size, pixels.data());
    };
    std::shared_ptr<sharedwork::Job> decoder;
    pngfast::Info png;
    if (pngfast::ReadInfo(file.data(), file.size(), png))
    {
        if (prepare(png.width, png.height)) decoder = pngfast::Start(file.data(), file.size(), png, enlarger);
    }
    else if (auto jpeg = std::make_unique<jpegfast::File>(); jpeg->Read(file.data(), file.size()) && prepare(jpeg->info.width, jpeg->info.height))
        decoder = jpegfast::Start(std::move(jpeg), enlarger);
    return decoder && decoder->Finish() ? pixels : Bytes();
}

// Enlarging in integers against the same weights in double precision, for every pair of sizes it covers up to 4096.
static void TestBlend()
{
    constexpr uint32_t Largest = 4096;
    std::mt19937 random(7);
    Bytes source(size_t(Largest) * 4);
    for (uint8_t& b : source) b = static_cast<uint8_t>(random());
    Bytes exact(size_t(Largest) * 4), ours(exact.size());
    picturescale::TriangleFilter filter = pictures::Triangle();
    bool rowsEqual = true, columnsEqual = true;
    for (uint32_t target = 4; target <= Largest; target *= 2)
        for (uint32_t from = 2; from < target; from++)
        {
            const picturescale::WeightTable table(g_resources, &filter, target, from);
            const picturescale::Blend blend(target, from);
            imgresize::Rows(source.data(), 0, exact.data(), 0, table.Get(), 1);
            blend.Row(source.data(), ours.data(), table.Get());
            rowsEqual &= !memcmp(exact.data(), ours.data(), size_t(target) * 4);

            constexpr uint32_t Width = 9;                                  // one vector and a rest
            constexpr ptrdiff_t Pitch = 16;                                // the rows may overlap: any bytes will do
            const uint32_t rows = (std::min)(from, static_cast<uint32_t>((source.size() - Width * 4) / Pitch));
            for (uint32_t y = from % 16; y < target && table.Get().line[y].end <= rows; y += 16)
            {
                imgresize::Columns(source.data(), 0, Pitch, exact.data(), 0, table.Get(), Width, y, y + 1);
                blend.Column(source.data(), Pitch, y, ours.data(), Width, table.Get());
                columnsEqual &= !memcmp(exact.data(), ours.data(), Width * 4);
            }
        }
    Check(rowsEqual, "along the rows, every byte as with the shipped weights");
    Check(columnsEqual, "along the columns as well");
}

static void TestThreads(const std::vector<File>& files, const std::filesystem::path& folder)
{
    printf("several threads\n");
    const std::vector<Result> shipped = MakeAll(files);
    Install(folder);
    WaitForStore();
    // The fake file system hands out one file, so every thread decodes on its own with the calls of the rewrite.
    std::atomic<int> wrong{ 0 };
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 4; t++)
        threads.emplace_back([&, t] {
            for (size_t i = 0; i < files.size() * 4; i++)
            {
                const Bytes& file = files[(i + t) % files.size()].bytes;
                if (DecodeAlone(file) != DecodeAlone(file)) wrong++;
            }
        });
    for (int round = 0; round < 3; round++) if (!Same(files, shipped, MakeAll(files))) wrong++;
    for (std::thread& t : threads) t.join();
    Check(!wrong, "the same pixels");
    pictures::Remove();
    CloseStore();
}

int wmain(int argc, wchar_t** argv)
{
    const std::filesystem::path work = argc > 1 ? argv[1] : (std::filesystem::temp_directory_path() / L"picturestest").wstring();
    std::filesystem::create_directories(work);
    int folders = 0;
    const auto folder = [&] {
        const std::filesystem::path made = work / (L"store" + std::to_wstring(folders++));
        std::filesystem::create_directories(made);
        for (const auto& f : std::filesystem::directory_iterator(made)) std::filesystem::remove(f.path());
        return made;
    };

    SetDllDirectoryW((Game + L"bin\\win64").c_str());
    g_resources = reinterpret_cast<unsigned char*>(LoadLibraryW((Game + L"garrysmod\\bin\\win64\\resources.dll").c_str()));
    SetDllDirectoryW(nullptr);
    if (!g_resources) { printf("picturestest: SKIPPED, resources.dll of the game not found\n"); return 0; }
    if (const char* const why = pictures::Check(g_resources)) { printf("FAIL: %s\n", why); return 1; }
    constexpr size_t RvaInitialise = 0xE510, RvaFileSystem = 0xDC658;
    reinterpret_cast<void (*)(int)>(g_resources + RvaInitialise)(0);
    static FakeHardware hardware;
    *reinterpret_cast<void**>(g_resources + RvaFileSystem) = &g_files;
    *reinterpret_cast<void**>(g_resources + pictures::RvaHardwareConfig) = &hardware;
    // the shipped times are those of 0.2.87, which scales on several threads already
    if (const char* const why = imgresize::Install(g_resources)) printf("image resize: %s\n", why);

    const Bytes before(g_resources + 0x2850, g_resources + 0x3170);
    std::vector<File> odd = OddFiles();
    const std::vector<File> jpegs = OddJpegs();
    std::vector<File> backgrounds = Collect(Game + L"garrysmod\\backgrounds", 16);
    TestEqual(odd, folder(), "made PNG files");
    TestEqual(jpegs, folder(), "made JPEG files");
    printf("enlarging\n");
    TestBlend();
    odd.insert(odd.end(), jpegs.begin(), jpegs.end());
    std::vector<File> damaged;
    std::mt19937 random(5);
    std::vector<File> icons;
    for (const File& f : Collect(Game + L"garrysmod\\html", 200)) if (f.bytes.size() < 60000) icons.push_back(f);
    for (int i = 0; i < 3000; i++)
    {
        const std::vector<File>& from = i % 2 && !icons.empty() ? icons : odd;
        const File& f = from[random() % from.size()];
        damaged.push_back({ f.name, Damage(f.bytes, random) });
    }
    TestEqual(damaged, folder(), "damaged files");
    TestThreads(odd, folder());
    if (!backgrounds.empty())
    {
        TestEqual(backgrounds, folder(), "the game's backgrounds");
        TestStore(backgrounds.front(), folder());
        backgrounds.resize((std::min)(backgrounds.size(), size_t(6)));
        for (const bool progressive : { false, true })
        {
            testjpeg::Kind kind = { 1920, 1080, { { 2, 2 }, { 1, 1 }, { 1, 1 } }, progressive };
            kind.largest = 20;
            backgrounds.push_back({ progressive ? "made, progressive" : "made, no restart markers", testjpeg::Encoder::Make(kind, 1) });
        }
        TestTimes(backgrounds, folder());
    }
    TestLimit(folder());
    if (argc > 2) TestEqual(Collect(argv[2], 6000), folder(), "more pictures");
    Check(before == Bytes(g_resources + 0x2850, g_resources + 0x3170), "removal leaves the shipped code");

    for (int i = 0; i < folders; i++) std::filesystem::remove_all(work / (L"store" + std::to_wstring(i)));
    printf(g_fail ? "picturestest: %d FAILED\n" : "picturestest: ok\n", g_fail);
    return g_fail ? 1 : 0;
}
