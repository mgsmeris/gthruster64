// The lightmap pixel conversion against the stock material system: the stock DLL (materialsystem.dll, sha256 2f26f006...e788) is
// loaded into the test process and its own writers (LDR 0x2E0F0, integer HDR 0x2DB90, float HDR 0x2D8E0, bumped LDR 0x2B020, and
// the table builder 0x3B4F0 and float to half 0x2EA30) are called on random texels; LightmapEncoder must give the same bytes.
// Also the last page's size rule (power of two rows, aspect limit) of LightmapLayout.
// Usage: lightmaptest [game folder]
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "lightmap_convert.h"
#include "lightmap_batch.h"
#include "lightmap_layout.h"

#pragma comment(lib, "bcrypt.lib")

namespace {

using g64ms::LightmapFormat;
using g64ms::LightmapTexelBytes;

constexpr const char* kStockSha256 = "2f26f00671e6706a85d1fc9ebf96c3c2c8e6ba80d8e3ccae5ba48781e4e6e788";
constexpr uint64_t kPreferredBase = 0x180000000ull;
constexpr float kTableTolerance = 1e-6f;   // the stock vector pow is not correctly rounded; the texels still come out equal

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("  %s: %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : " - ", detail.c_str());
    if (!ok) ++g_failures;
}

std::string sha256Hex(const std::vector<uint8_t>& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t digest[32] = {};
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return hex;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        if (BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) >= 0 && BCryptFinishHash(hash, digest, sizeof digest, 0) >= 0) {
            char text[3];
            for (const uint8_t byte : digest) {
                std::snprintf(text, sizeof text, "%02x", byte);
                hex += text;
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return hex;
}

// The pixel writer the stock conversion functions fill (CPixelWriter): only the fields they read.
struct PixelWriter {
    uint8_t before[0x68];
    uint8_t* base;          // 0x68
    uint8_t* cursor;        // 0x70
    uint16_t stride;        // 0x78
    uint8_t bytesPerPixel;  // 0x7A
    uint8_t flags;          // 0x7B: 1 float format, 2 half floats
    int16_t shift[4];       // 0x7C: r, g, b, a
    uint32_t mask[4];       // 0x84
    uint8_t after[0x20];

    PixelWriter(uint8_t* destination, int width, LightmapFormat format) : before{}, after{} {
        base = cursor = destination;
        bytesPerPixel = static_cast<uint8_t>(LightmapTexelBytes(format));
        stride = static_cast<uint16_t>(width * bytesPerPixel);
        flags = format == LightmapFormat::HdrFloat ? 2 : 0;
        const int bits = format == LightmapFormat::Ldr ? 8 : 16;
        for (int channel = 0; channel < 4; ++channel) {
            shift[channel] = static_cast<int16_t>(channel * bits);
            mask[channel] = (1u << bits) - 1;
        }
    }
};
static_assert(offsetof(PixelWriter, base) == 0x68 && offsetof(PixelWriter, stride) == 0x78 && offsetof(PixelWriter, shift) == 0x7C &&
              offsetof(PixelWriter, mask) == 0x84);

class StockMaterialSystem {
public:
    ~StockMaterialSystem() {
        if (module_) FreeLibrary(module_);
    }

    bool load(const std::string& gameFolder, std::string& error) {
        const std::string directory = gameFolder + "\\bin\\win64";
        const std::string path = directory + "\\materialsystem.dll";
        std::ifstream file(path, std::ios::binary);
        if (!file) return error = "not found: " + path, false;
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        if (sha256Hex(bytes) != kStockSha256) return error = "not the build the addresses were read from: " + path, false;
        SetDllDirectoryA(directory.c_str());
        module_ = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module_) return error = "does not load, error " + std::to_string(GetLastError()), false;
        return true;
    }

    template <class Function>
    Function function(uint64_t address) const { return reinterpret_cast<Function>(pointer(address)); }
    uint8_t* pointer(uint64_t address) const { return reinterpret_cast<uint8_t*>(module_) + (address - kPreferredBase); }

private:
    HMODULE module_ = nullptr;
};

// What the stock functions reach for through the hardware configuration pointer (0x1820EA478): it only has to exist and answer
// the HDR type the UpdateLightmap dispatch asks, which the functions called here do not.
void* g_fakeVtable[128] = {};
struct FakeHardware { void** vtable = g_fakeVtable; } g_fakeHardware;

struct Stock {
    StockMaterialSystem dll;
    using BuildTable = void (*)(float gamma, float unused, float overbright, char allowCheats, char linearFrameBuffer);
    using WriteTexels = void (*)(PixelWriter*, const float* source, const int* size, const int* offset, int* copy);
    using WriteTexelsFloat = void (*)(PixelWriter*, const float* source, const int* size, const int* offset);
    using WriteBumped = void (*)(PixelWriter*, const float* image, const float* bump1, const float* bump2, const float* bump3, const int* size,
                                 const int* offset, int* copy);
    using BuildColorSpace = void (*)(float screenGamma, float textureGamma, float brightness, int overbright);
    using FloatToHalf = void (*)(uint16_t*, float);
};

float randomLight(std::mt19937& random) {
    switch (random() % 8) {
    case 0: return std::uniform_real_distribution<float>(-1.0f, 0.0f)(random);
    case 1: return std::uniform_real_distribution<float>(0.0f, 0.01f)(random);
    case 2: return std::uniform_real_distribution<float>(0.0f, 1.0f)(random);
    case 3: return std::uniform_real_distribution<float>(1.0f, 4.0f)(random);
    case 4: return std::uniform_real_distribution<float>(4.0f, 40.0f)(random);
    case 5: return static_cast<float>(random() % 4097) / 1024.0f;               // on the table's grid
    case 6: return (static_cast<float>(random() % 8192) + 0.5f) / 2048.0f;      // half way between grid points
    default: return std::uniform_real_distribution<float>(0.0f, 2.0f)(random);
    }
}

void testFormat(const Stock& stock, const g64ms::LightmapEncoder& encoder, g64ms::LightmapFormat format, const char* name, uint64_t function, bool hasCopy) {
    constexpr int kWidth = 64, kHeight = 64;
    std::mt19937 random(1234 + static_cast<unsigned>(format));
    std::vector<float> source(static_cast<size_t>(kWidth) * kHeight * 4);
    for (float& value : source) value = randomLight(random);
    const size_t texelBytes = g64ms::LightmapTexelBytes(format);
    std::vector<uint8_t> ours(static_cast<size_t>(kWidth) * kHeight * texelBytes), theirs(ours.size());
    encoder.encodeBlock(format, kWidth, kHeight, source.data(), nullptr, nullptr, nullptr, ours.data(), static_cast<size_t>(kWidth) * texelBytes);
    PixelWriter writer(theirs.data(), kWidth, format);
    const int size[2] = {kWidth, kHeight}, offset[2] = {0, 0};
    if (hasCopy) stock.dll.function<Stock::WriteTexels>(function)(&writer, source.data(), size, offset, nullptr);
    else stock.dll.function<Stock::WriteTexelsFloat>(function)(&writer, source.data(), size, offset);
    size_t differing = 0, firstDifference = ours.size();
    for (size_t i = 0; i < ours.size(); ++i)
        if (ours[i] != theirs[i]) {
            if (!differing) firstDifference = i;
            ++differing;
        }
    char detail[160] = {};
    if (differing) {
        const size_t texel = firstDifference / texelBytes;
        std::snprintf(detail, sizeof detail, "%zu of %zu bytes differ; first: texel %zu (%g %g %g %g) ours %02x stock %02x", differing, ours.size(), texel,
                      source[texel * 4], source[texel * 4 + 1], source[texel * 4 + 2], source[texel * 4 + 3], ours[firstDifference], theirs[firstDifference]);
    }
    check(differing == 0, name, detail);
}

void testBumped(const Stock& stock, const g64ms::LightmapEncoder& encoder, LightmapFormat format, const char* name, uint64_t function) {
    constexpr int kWidth = 32, kHeight = 32;
    std::mt19937 random(99 + static_cast<unsigned>(format));
    std::vector<float> image(kWidth * kHeight * 4), bumps[3];
    for (auto& bump : bumps) bump.resize(image.size());
    for (size_t i = 0; i < image.size(); ++i) {
        image[i] = randomLight(random);
        for (auto& bump : bumps) bump[i] = random() % 16 ? randomLight(random) : 0.0f;
    }
    const size_t texelBytes = LightmapTexelBytes(format);
    const size_t rowBytes = static_cast<size_t>(kWidth) * 4 * texelBytes;
    std::vector<uint8_t> ours(rowBytes * kHeight), theirs(ours.size());
    encoder.encodeBlock(format, kWidth, kHeight, image.data(), bumps[0].data(), bumps[1].data(), bumps[2].data(), ours.data(), rowBytes);
    PixelWriter writer(theirs.data(), kWidth * 4, format);
    const int size[2] = {kWidth, kHeight}, offset[2] = {0, 0};
    stock.dll.function<Stock::WriteBumped>(function)(&writer, image.data(), bumps[0].data(), bumps[1].data(), bumps[2].data(), size, offset, nullptr);
    size_t differing = 0, first = 0;
    for (size_t i = 0; i < ours.size(); ++i)
        if (ours[i] != theirs[i] && !differing++) first = i;
    char detail[200] = {};
    if (differing) {
        const size_t texelIndex = first / texelBytes, row = texelIndex / (kWidth * 4), column = texelIndex % (kWidth * 4);
        std::snprintf(detail, sizeof detail, "%zu of %zu bytes differ; first: row %zu column %zu (image %zu) byte %zu ours %02x stock %02x", differing, ours.size(), row, column,
                      column / kWidth, first % texelBytes, ours[first], theirs[first]);
    }
    check(differing == 0, name, detail);
}

void testHalf(const Stock& stock) {
    std::mt19937 random(7);
    size_t differing = 0;
    float first = 0;
    for (int i = 0; i < 200000; ++i) {
        uint32_t bits = random();
        if (i % 4 == 0) bits = (bits & 0x807FFFFF) | ((random() % 40 + 100) << 23);   // exponents around the denormal range
        float value;
        std::memcpy(&value, &bits, sizeof value);
        if (value != value) continue;
        uint16_t theirs = 0;
        stock.dll.function<Stock::FloatToHalf>(0x18002ea30)(&theirs, value);
        if (g64ms::LightmapFloatToHalf(value) != theirs && !differing++) first = value;
    }
    check(differing == 0, "float to half equals the stock conversion", differing ? std::to_string(differing) + " differ, first " + std::to_string(first) : "");
}

void testTable(const Stock& stock, const g64ms::LightmapEncoder& encoder) {
    // the stock table is read back from the DLL's data (0x1820EABE0)
    const float* table = reinterpret_cast<const float*>(stock.dll.pointer(0x1820EABE0));
    int differing = 0;
    float worst = 0;
    for (int i = 0; i < 4096; ++i) {
        worst = (std::max)(worst, std::abs(table[i] - encoder.tableValue(i)));
        if (std::abs(table[i] - encoder.tableValue(i)) > kTableTolerance) ++differing;
    }
    check(differing == 0, "the correction table equals the stock one (gamma 2.2, overbright 2)", std::to_string(differing) + " of 4096 differ by more than 1e-6, worst " + std::to_string(worst));
    const float* bumpTable = reinterpret_cast<const float*>(stock.dll.pointer(0x1820FFBD0));
    int bumpDiffering = 0;
    for (int i = 0; i < 4096; ++i) bumpDiffering += std::abs(bumpTable[i] - encoder.tableValue(i)) > kTableTolerance;
    check(bumpDiffering == 0, "the bumped path's table equals it too", std::to_string(bumpDiffering) + " differ");
}

void testLastPage() {
    struct Observer final : g64ms::LightmapObserver {
        void pageRange(const void*, int, int) override {}
        void usesWhiteLightmap(const void*) override {}
        void warn(const char*, int, int) override {}
    } observer;
    for (const int aspect : {16384, 2}) {
        g64ms::LightmapLayout layout(observer, 4096, 4096, aspect);
        layout.begin();
        int offset[2];
        int material = 0;
        layout.allocate(60, 30, offset, &material);   // one block: the packer uses 30 or 31 rows
        layout.end();
        int width = 0, height = 0;
        layout.pageSize(0, width, height);
        const int rows = 32;                         // the next power of two of the rows used
        const int expected = aspect >= 16 ? rows : width / aspect;
        check(width == 512 && height == expected, aspect == 2 ? "the last page is not flatter than the hardware's aspect limit" : "the last page is trimmed to a power of two of its rows",
              std::to_string(width) + "x" + std::to_string(height) + " (want 512x" + std::to_string(expected) + ")");
    }
}

// Pages filled through LightmapBatch end up as the same blocks written one by one, and pages written completely take one write.
void testBatch() {
    constexpr int kPageWidth = 64, kPageHeight = 32, kPages = 3, kBlock = 8;
    constexpr size_t kTexelBytes = 8, kPageRow = kPageWidth * kTexelBytes;
    using Pages = std::vector<std::vector<uint8_t>>;
    const Pages black(kPages, std::vector<uint8_t>(kPageRow * kPageHeight));
    Pages batched = black, single = black;
    int writes = 0;
    const auto put = [&](Pages& pages, int page, int x, int y, int width, int height, const uint8_t* texels, size_t rowBytes) {
        for (int row = 0; row < height; ++row)
            std::memcpy(pages[static_cast<size_t>(page)].data() + (y + row) * kPageRow + x * kTexelBytes, texels + row * rowBytes, width * kTexelBytes);
    };
    const auto write = [&](int page, int x, int y, int width, int height, const uint8_t* texels, size_t rowBytes) {
        ++writes;
        put(batched, page, x, y, width, height, texels, rowBytes);
    };
    g64ms::LightmapBatch batch;
    std::mt19937 random(5);
    const auto update = [&](int page, int x, int y) {
        const g64ms::LightmapBatch::Rect rect{x, y, kBlock, kBlock};
        std::vector<uint8_t> texels(kBlock * kBlock * kTexelBytes);
        for (uint8_t& byte : texels) byte = static_cast<uint8_t>(random());
        std::memcpy(batch.add(page, rect, kPageWidth, kPageHeight, kTexelBytes, write), texels.data(), texels.size());
        put(single, page, x, y, kBlock, kBlock, texels.data(), kBlock * kTexelBytes);
    };
    // Every second block of each page is allocated: the engine's packing leaves gaps.
    const auto updateAll = [&](int page) {
        for (int y = 0; y < kPageHeight; y += kBlock)
            for (int x = 0; x < kPageWidth; x += 2 * kBlock) update(page, x, y);
    };
    for (int page = 0; page < kPages; ++page) batch.addAllocated(page, kPageWidth * kPageHeight / 2);

    batch.begin();
    updateAll(0);
    updateAll(1);
    update(2, 0, 0);
    batch.end(write);
    check(batched == single && writes == kPages, "new lightmap pages take one write each, the rest of a page is black", std::to_string(writes) + " writes");

    writes = 0;
    batch.begin();
    update(2, 16, 8);
    update(2, 32, 8);
    update(0, 16, 0);
    batch.end(write);
    check(batched == single && writes == 3, "blocks of a page that holds others are written on their own", std::to_string(writes) + " writes");

    writes = 0;
    batch.begin();
    updateAll(1);
    updateAll(0);
    batch.end(write);
    check(batched == single && writes == 2, "all blocks of a page again take one write", std::to_string(writes) + " writes");

    writes = 0;
    batch.begin();
    constexpr int kBlocksPerPage = (kPageHeight / kBlock) * (kPageWidth / (2 * kBlock));
    for (int i = 0; i < kBlocksPerPage; ++i) update(1, 0, 0);
    batch.end(write);
    check(batched == single && writes == kBlocksPerPage, "one block many times does not pass for a whole page", std::to_string(writes) + " writes");

    batch.reset();
    batched = single;
    writes = 0;
    batch.noteWritten(0);
    batch.begin();
    update(0, 32, 16);
    batch.end(write);
    check(batched == single && writes == 1, "a page first written outside a batch keeps what it holds", std::to_string(writes) + " writes");
}

}   // namespace

int main(int argc, char** argv) {
    const std::string game = argc > 1 ? argv[1] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    std::printf("lightmaptest\n");
    Stock stock;
    std::string error;
    if (!stock.dll.load(game, error)) return std::printf("stock material system: %s\n", error.c_str()), 2;
    // the stock DLL's hardware configuration pointer must be set for the table builder to apply the overbright factor
    *reinterpret_cast<void**>(stock.dll.pointer(0x1820EA478)) = &g_fakeHardware;
    stock.dll.function<Stock::BuildTable>(0x18003B4F0)(2.2f, 0.0f, 2.0f, 1, 0);
    stock.dll.function<Stock::BuildColorSpace>(0x18006A1D0)(2.2f, 2.2f, 1.0f, 2);   // the mathlib tables, the bumped writer's

    const g64ms::LightmapEncoder encoder(2.2f, 2);
    testTable(stock, encoder);
    testFormat(stock, encoder, g64ms::LightmapFormat::Ldr, "LDR texels equal the stock writer", 0x18002e0f0, true);
    testFormat(stock, encoder, g64ms::LightmapFormat::HdrInteger, "integer HDR texels equal the stock writer", 0x18002db90, true);
    testFormat(stock, encoder, g64ms::LightmapFormat::HdrFloat, "float HDR texels equal the stock writer", 0x18002d8e0, false);
    testBumped(stock, encoder, LightmapFormat::Ldr, "bumped LDR block (base and three bump images) equals the stock writer", 0x18002b020);
    testBumped(stock, encoder, LightmapFormat::HdrInteger, "bumped integer HDR block equals the stock writer", 0x180029c20);
    testBumped(stock, encoder, LightmapFormat::HdrFloat, "bumped float HDR block equals the stock writer", 0x180029210);
    testHalf(stock);
    testLastPage();
    testBatch();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
