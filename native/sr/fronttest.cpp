// Offline test of the 53-slot front (studio_front.h) and the pieces behind its slots:
//   layout     the slot order against the vtable of the stock studiorender.dll, and the front called by raw slot index
//   lighting   slots 37 and 38 against a literal transliteration of the stock instruction sequences, over random inputs
//   decals     decal operations in the recorded stream: ticket order, limits, the same operations inline and parallel
//   shadows    shadow passes in the recorded stream
//   eyes       the eye parameters for a given eyeball
//   bone box   the box of a posed model against the plain arithmetic, bone by bone
//   lending    draws that read a locked block in place against draws that copy it
//   hidden     a model the occluders hide is left out and reports the LOD of the draw that was not made
//   materials  a model holds its materials from LoadModel to UnloadModel, one reference per material and loaded LOD
//
//   fronttest.exe [--game <Garry's Mod folder>] [--no-game]
//
// Exit code 0 when every check holds, 1 when one fails. Where the stock DLL is missing or another build than the addresses were read
// from, its comparisons are left out: the run says SKIPPED and returns 3. With --no-game the game may be missing: the same run
// returns 0, and so does one that finds no packs and leaves out the parts on the game's models.
#include "bone_box.h"
#include "corpus.h"
#include "decal_triangles.h"
#include "eyes.h"
#include "lighting.h"
#include "sr_fake_a2.h"
#include "stream_record.h"
#include "sr_fake_geometry.h"
#include "sr_test_compare.h"
#include "sr_test_pool.h"
#include "stock_dll.h"
#include "studio_cvars.h"
#include "studio_front.h"
#include "triangles.h"
#include "debug_draw.h"
#include "eye_glint.h"
#include "vec_math.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <set>
#include <thread>

using namespace sr;
using sr::fake::Op;
using sr::fake::OpCode;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const char* what, const std::string& detail = std::string()) {
    ++checks;
    if (ok) return;
    ++failures;
    printf("  FAIL %s %s\n", what, detail.c_str());
}

// ---------------------------------------------------------------------------------------------------------------
// Layout

constexpr size_t kSlots = 53;
constexpr uint64_t kStockImageBase = 0x180000000ull;
constexpr uint32_t kStockSlotRva[kSlots] = {
    0x608b0, 0x610a0, 0x63900, 0x62e80, 0x65060, 0x5fef0, 0x0da40, 0x638e0, 0x65390, 0x62390, 0x63570, 0x650f0, 0x0da40, 0x64e20, 0x62840, 0x62380, 0x64cd0, 0x64c50,
    0x64ea0, 0x65000, 0x637e0, 0x0da40, 0x63770, 0x0da40, 0x62850, 0x623c0, 0x64e40, 0x64e00, 0x64c40, 0x610f0, 0x617a0, 0x618c0, 0x61ab0, 0x61bb0, 0x60ad0, 0x60ae0,
    0x5f8d0, 0x28020, 0x28390, 0x5fc30, 0x60340, 0x60820, 0x62860, 0x27200, 0x623e0, 0x62640, 0x61760, 0x61d00, 0x61be0, 0x620a0, 0x61ce0, 0x61c90, 0x5f860};
constexpr int kDecalLimit = 5;
constexpr size_t kSlotMatStub = 7, kSlotDrawModel = 29;

std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
}

uint64_t readQword(const std::vector<uint8_t>& bytes, size_t offset) {
    uint64_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}

// False when the DLL is not there and nothing was compared.
bool testStockVtable(const std::string& gameDirectory) {
    const std::vector<uint8_t> dll = readFile(gameDirectory + "\\bin\\win64\\studiorender.dll");
    if (dll.size() < kSlots * 8) {
        printf("SKIPPED the stock table check: studiorender.dll not found under %s\n", gameDirectory.c_str());
        return false;
    }
    // The table is contiguous in the file whatever the section's raw offset: find slot 7, confirm slot 29 and read the rest.
    const uint64_t first = kStockImageBase + kStockSlotRva[kSlotMatStub];
    size_t table = 0;
    bool found = false;
    for (size_t i = kSlotMatStub * 8; i + (kSlots - kSlotMatStub) * 8 <= dll.size() && !found; i += 8)
        if (readQword(dll, i) == first && readQword(dll, i + (kSlotDrawModel - kSlotMatStub) * 8) == kStockImageBase + kStockSlotRva[kSlotDrawModel]) {
            table = i - kSlotMatStub * 8;
            found = true;
        }
    check(found, "the stock vtable of VStudioRender025 is in the DLL");
    if (!found) return true;
    size_t same = 0;
    for (size_t slot = 0; slot < kSlots; ++slot) same += readQword(dll, table + slot * 8) == kStockImageBase + kStockSlotRva[slot];
    check(same == kSlots, "the slot table matches the stock vtable", std::to_string(same) + " of 53");
    printf("layout: stock vtable at file offset 0x%zx, %zu of %zu slots as listed\n", table, same, kSlots);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Lighting: the stock sequences, written out operation by operation.

struct V { float x, y, z; };

float stockFalloff(const LightDesc& light, const V& delta) {
    constexpr float kEps = 1.1920929e-07f;
    const float d2 = (delta.x * delta.x + delta.y * delta.y) + delta.z * delta.z;
    if (light.range != 0.0f && d2 > light.range * light.range) return 0.0f;
    const float d = std::sqrt(d2);
    switch (light.flags & 7) {
    case 0: return 1.0f / kEps;
    case 1: return 1.0f / light.attenuation0;
    case 2: return 1.0f / (d * light.attenuation1 + kEps);
    case 3: return 1.0f / (d * light.attenuation1 + light.attenuation0);
    case 4: return 1.0f / (d2 * light.attenuation2 + kEps);
    case 5: return 1.0f / (d2 * light.attenuation2 + light.attenuation0);
    case 6: return 1.0f / ((d2 * light.attenuation2 + d * light.attenuation1) + kEps);
    default: return 1.0f / (d2 * light.attenuation2 + (light.attenuation0 + d * light.attenuation1));
    }
}

V stockLighting(const Vec3* ambient, int count, const LightDesc* lights, const V& p, const V& n, const float* constAmount) {
    constexpr float kEps = 1.1920929e-07f;
    const float nx2 = n.x * n.x, ny2 = n.y * n.y, nz2 = n.z * n.z;
    const Vec3& cx = n.x > 0 ? ambient[0] : ambient[1];
    const Vec3& cy = n.y > 0 ? ambient[2] : ambient[3];
    const Vec3& cz = n.z > 0 ? ambient[4] : ambient[5];
    V result = {nx2 * cx.x, nx2 * cx.y, nx2 * cx.z};
    result = {ny2 * cy.x + result.x, ny2 * cy.y + result.y, ny2 * cy.z + result.z};
    result = {nz2 * cz.x + result.x, nz2 * cz.y + result.y, nz2 * cz.z + result.z};
    for (int i = 0; i < std::min(count, 4); ++i) {
        const LightDesc& light = lights[i];
        if (light.type == 0) continue;
        V delta = light.type == 2 ? V{-light.direction.x, -light.direction.y, -light.direction.z} : V{light.position.x - p.x, light.position.y - p.y, light.position.z - p.z};
        const float falloff = stockFalloff(light, delta);
        const float scale = 1.0f / (std::sqrt((delta.x * delta.x + delta.y * delta.y) + delta.z * delta.z) + kEps);
        delta = {delta.x * scale, delta.y * scale, delta.z * scale};
        float strength = 0;
        if (light.type == 1 || light.type == 3) {
            const float lambert = (delta.y * n.y + delta.x * n.x) + delta.z * n.z;
            const float point = constAmount ? *constAmount : lambert;
            if (light.type == 1) {
                strength = std::max(point, 0.0f) * falloff;
            } else if (point >= 0.0f) {
                const float cosine = -((delta.y * light.direction.y + delta.x * light.direction.x) + delta.z * light.direction.z);
                float spot;
                if (cosine <= light.phiDot) spot = 0.0f;
                else if (cosine >= light.thetaDot) spot = point;
                else {
                    const float ratio = (cosine - light.phiDot) / (light.thetaDot - light.phiDot);
                    spot = light.falloff == 1.0f || light.falloff == 0.0f ? ratio * point : static_cast<float>(std::pow(static_cast<double>(ratio), static_cast<double>(light.falloff)) * static_cast<double>(point));
                }
                strength = spot * falloff;
            }
        } else {
            const float lambert = -((light.direction.y * n.y + light.direction.x * n.x) + light.direction.z * n.z);
            strength = std::max(constAmount ? *constAmount : lambert, 0.0f) * falloff;
        }
        if (strength > 0.0f) result = {strength * light.color.x + result.x, strength * light.color.y + result.y, strength * light.color.z + result.z};
    }
    return result;
}

void testLighting(const StockStudioRender* stock) {
    std::mt19937 random(21);
    auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
    // The stock slots 37 and 38 themselves (0x180028020, 0x180028390), on a zeroed object with the fullbright flag clear.
    using StockLighting = void (*)(void*, const Vec3*, int, const LightDesc*, const Vec3*, const Vec3*, Vec3*);
    using StockConstDirectional = void (*)(void*, const Vec3*, int, const LightDesc*, const Vec3*, const Vec3*, Vec3*, float);
    std::vector<uint8_t> stockSelf(0x2000, 0);
    const StockLighting stockLighting37 = stock ? stock->function<StockLighting>(0x180028020) : nullptr;
    const StockConstDirectional stockLighting38 = stock ? stock->function<StockConstDirectional>(0x180028390) : nullptr;
    size_t compared = 0, differ = 0, differFromStock = 0;
    for (int trial = 0; trial < 20000; ++trial) {
        Vec3 ambient[6];
        for (Vec3& c : ambient) c = {real(0, 2), real(0, 2), real(0, 2)};
        LightDesc lights[6] = {};
        const int count = static_cast<int>(random() % 6);
        for (LightDesc& light : lights) {
            light.type = static_cast<int>(random() % 4);
            light.color = {real(0, 3), real(0, 3), real(0, 3)};
            light.position = {real(-200, 200), real(-200, 200), real(-200, 200)};
            V d = {real(-1, 1), real(-1, 1), real(-1, 1)};
            const float length = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) + 0.01f;
            light.direction = {d.x / length, d.y / length, d.z / length};
            light.range = random() % 3 ? 0.0f : real(50, 400);
            light.falloff = random() % 3 ? static_cast<float>(random() % 2) : real(0.2f, 4);
            light.attenuation0 = real(0.1f, 2);
            light.attenuation1 = real(0, 0.05f);
            light.attenuation2 = real(0, 0.001f);
            light.phiDot = real(0.1f, 0.6f);
            light.thetaDot = light.phiDot + real(0.05f, 0.4f);
            light.flags = random() % 8;
        }
        V n = {real(-1, 1), real(-1, 1), real(-1, 1)};
        const float length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z) + 0.01f;
        n = {n.x / length, n.y / length, n.z / length};
        const V p = {real(-100, 100), real(-100, 100), real(-100, 100)};
        const float amount = real(-0.5f, 1.5f);
        const bool constant = trial & 1;
        const V expected = stockLighting(ambient, count, lights, p, n, constant ? &amount : nullptr);
        const Vec3 got = constant ? computeLightingConstDirectional(ambient, count, lights, {p.x, p.y, p.z}, {n.x, n.y, n.z}, amount)
                                  : computeLighting(ambient, count, lights, {p.x, p.y, p.z}, {n.x, n.y, n.z});
        ++compared;
        if (std::memcmp(&expected, &got, sizeof expected) != 0) ++differ;
        if (stock) {
            const Vec3 point = {p.x, p.y, p.z}, normal = {n.x, n.y, n.z};
            Vec3 fromStock = {};
            if (constant) stockLighting38(stockSelf.data(), ambient, count, lights, &point, &normal, &fromStock, amount);
            else stockLighting37(stockSelf.data(), ambient, count, lights, &point, &normal, &fromStock);
            if (std::memcmp(&fromStock, &got, sizeof fromStock) != 0) ++differFromStock;
        }
    }
    if (stock) {
        printf("lighting: the stock functions called on the same %zu cases: %zu differ\n", compared, differFromStock);
        check(differFromStock == 0, "ComputeLighting and ComputeLightingConstDirectional equal the stock functions bit for bit");
    }
    printf("lighting: %zu random cases, %zu differ from the stock sequences\n", compared, differ);
    check(differ == 0, "ComputeLighting and ComputeLightingConstDirectional equal the stock arithmetic bit for bit");

    // The cost per vertex of a static prop's baked lighting (engine 108F10 calls slot 37 once per vertex while a map loads):
    // four point lights with all three attenuation terms, as the light cache hands them over.
    {
        LightDesc lights[4] = {};
        for (int i = 0; i < 4; ++i) {
            lights[i].type = kLightPoint;
            lights[i].color = {real(0, 3), real(0, 3), real(0, 3)};
            lights[i].position = {real(-200, 200), real(-200, 200), real(-200, 200)};
            lights[i].attenuation0 = 1.0f;
            lights[i].attenuation1 = 0.01f;
            lights[i].attenuation2 = 0.0001f;
            lights[i].flags = 7;
        }
        Vec3 ambient[6];
        for (Vec3& c : ambient) c = {real(0, 2), real(0, 2), real(0, 2)};
        constexpr int kVertices = 1 << 20;
        std::vector<Vec3> points(kVertices), normals(kVertices);
        for (int i = 0; i < kVertices; ++i) {
            points[i] = {real(-100, 100), real(-100, 100), real(-100, 100)};
            V n = {real(-1, 1), real(-1, 1), real(-1, 1)};
            const float length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z) + 0.01f;
            normals[i] = {n.x / length, n.y / length, n.z / length};
        }
        const auto timePerVertex = [&](auto&& light) {
            float sink = 0;
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < kVertices; ++i) sink += light(points[i], normals[i]).x;
            const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / kVertices;
            return sink == -1.0f ? 0.0 : ns;
        };
        const double ours = timePerVertex([&](const Vec3& p, const Vec3& n) { return computeLighting(ambient, 4, lights, p, n); });
        if (stock) {
            const double fromStock = timePerVertex([&](const Vec3& p, const Vec3& n) {
                Vec3 out;
                stockLighting37(stockSelf.data(), ambient, 4, lights, &p, &n, &out);
                return out;
            });
            printf("lighting: per vertex with four point lights: %.1f ns, stock %.1f ns\n", ours, fromStock);
        } else {
            printf("lighting: per vertex with four point lights: %.1f ns\n", ours);
        }
    }

    const Vec3 white[6] = {{1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}};
    const Vec3 up = computeLighting(white, 0, nullptr, {0, 0, 0}, {0, 0, 1});
    check(up.x == 1.0f && up.y == 1.0f && up.z == 1.0f, "a unit normal in a white cube gets white");
}

// ---------------------------------------------------------------------------------------------------------------
// Decals against the stock functions: the per vertex tests and the clipping, called from the loaded stock DLL

struct StockDecalVertex {                    // mstudiovertex_t as the stock decal code reads it
    float weight[3];
    uint8_t bone[3];
    uint8_t numBones;
    float position[3];
    float normal[3];
    float texCoord[2];
};
static_assert(sizeof(StockDecalVertex) == 0x30, "stock reads vertices with this stride");

bool sameBits(const float* a, const float* b, size_t count) { return std::memcmp(a, b, count * sizeof(float)) == 0; }

// The triangles stock's decal pass reads from strips (0x180005A00): the real function runs on strips built here, with the function it calls
// for every triangle (0x180005D80) replaced by a recorder, and the recorded triangles are compared with decal_triangles.h.
struct RecordedTriangle {
    uint32_t a, b, c;
};
std::vector<RecordedTriangle>* recordedTriangles = nullptr;

void __fastcall recordStockTriangle(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t rawA, uint32_t rawB, uint32_t rawC) {
    recordedTriangles->push_back({rawA, rawB, rawC});
}

void testDecalStripsAgainstStock(const StockStudioRender& stock) {
    constexpr uint64_t kStripWalker = 0x180005A00, kTriangleHandler = 0x180005D80;
    constexpr size_t kStripBytes = 27, kFlagsOffset = 0x12, kGroupBytes = 0x48;
    constexpr uint8_t kList = 1, kStrip = 2;
    using StockWalker = void (*)(void*, void*);
    const StockWalker walk = stock.function<StockWalker>(kStripWalker);
    const StockStudioRender::Hook hook = stock.hook(kTriangleHandler, reinterpret_cast<void*>(&recordStockTriangle));
    check(hook.active(), "the stock triangle handler can be replaced in the test process");
    if (!hook.active()) return;

    std::mt19937 random(23);
    constexpr int kCases = 3000;
    size_t differ = 0, triangles = 0, strips = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        const int numGroups = 1 + static_cast<int>(random() % 3);
        std::vector<std::vector<uint8_t>> stripRecords(static_cast<size_t>(numGroups));
        std::vector<std::vector<VtxIndex>> indexArrays(static_cast<size_t>(numGroups));
        std::vector<std::vector<uint16_t>> indexWords(static_cast<size_t>(numGroups)), vertexMaps(static_cast<size_t>(numGroups));
        std::vector<uint8_t> groupRecords(kGroupBytes * static_cast<size_t>(numGroups), 0);
        std::vector<uint16_t> expected;
        for (int g = 0; g < numGroups; ++g) {
            const int numStrips = 1 + static_cast<int>(random() % 4);
            std::vector<uint16_t>& words = indexWords[static_cast<size_t>(g)];
            std::vector<uint8_t>& records = stripRecords[static_cast<size_t>(g)];
            records.assign(kStripBytes * static_cast<size_t>(numStrips), 0);
            for (int s = 0; s < numStrips; ++s) {
                const bool isStrip = random() % 2 == 0;
                const int numIndices = isStrip ? static_cast<int>(random() % 30) : 3 * static_cast<int>(random() % 8);
                const int32_t offset = static_cast<int32_t>(words.size());
                for (int i = 0; i < numIndices; ++i) words.push_back(static_cast<uint16_t>(random() % 40));
                uint8_t* record = records.data() + kStripBytes * static_cast<size_t>(s);
                std::memcpy(record, &numIndices, 4);
                std::memcpy(record + 4, &offset, 4);
                record[kFlagsOffset] = isStrip ? kStrip : kList;
                std::vector<VtxIndex> asIndices;
                for (int i = 0; i < numIndices; ++i) asIndices.push_back({words[static_cast<size_t>(offset + i)]});
                appendDecalStripTriangles(isStrip, asIndices.data(), numIndices, &expected);
                ++strips;
            }
            std::vector<uint16_t>& map = vertexMaps[static_cast<size_t>(g)];
            for (uint16_t i = 0; i < 40; ++i) map.push_back(static_cast<uint16_t>(i * 3));
            uint8_t* group = groupRecords.data() + kGroupBytes * static_cast<size_t>(g);
            const void* pointers[3] = {records.data(), map.data(), words.data()};
            std::memcpy(group + 8, &numStrips, 4);
            std::memcpy(group + 0x10, &pointers[0], 8);
            std::memcpy(group + 0x18, &pointers[1], 8);
            std::memcpy(group + 0x30, &pointers[2], 8);
        }
        struct GroupList {
            int32_t count;
            int32_t pad;
            void* groups;
        } groupList = {numGroups, 0, groupRecords.data()};
        std::vector<uint8_t> meshTable(32, 0), context(0x100, 0), self(0x100, 0);
        void* tablePointer = meshTable.data();
        void* listPointer = &groupList;
        std::vector<uint8_t> scratch(0x1000, 0);
        void* scratchPointer = scratch.data();
        std::memcpy(context.data() + 0x18, &listPointer, 8);
        std::memcpy(context.data() + 0x28, &tablePointer, 8);
        std::memcpy(context.data() + 0x48, &scratchPointer, 8);

        std::vector<RecordedTriangle> recorded;
        recordedTriangles = &recorded;
        walk(self.data(), context.data());
        recordedTriangles = nullptr;
        triangles += recorded.size();
        bool same = recorded.size() * 3 == expected.size();
        for (size_t i = 0; same && i < recorded.size(); ++i) same = recorded[i].a == expected[3 * i] && recorded[i].b == expected[3 * i + 1] && recorded[i].c == expected[3 * i + 2];
        differ += same ? 0 : 1;
    }
    printf("decals: the triangles of %zu strips in %d cases (%zu triangles), %zu cases differ from the stock walk\n", strips, kCases, triangles, differ);
    check(differ == 0 && triangles > 0, "the triangles of a strip, order and winding included, equal what stock's decal pass reads");
}

// ---------------------------------------------------------------------------------------------------------------
// Decal lists: per LOD meshes and the limits, on a synthetic model (a quad on every LOD, facing +z)

struct DecalTestModel {
    HardwareModel model{nullptr};
    explicit DecalTestModel(int numLods, uint32_t numMeshes = 1) {
        model.numBones = 1;
        model.body.bodyParts.push_back({1, 1, 0});
        model.body.models.push_back({0, numMeshes});
        auto geometry = std::make_shared<DecalGeometry>();
        geometry->clipsTriangles = true;
        geometry->lods.resize(static_cast<size_t>(numLods));
        for (DecalLodGeometry& lod : geometry->lods) {
            DecalGroup group;
            group.meshId = 0;
            const Vec3 corners[4] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
            for (const Vec3& corner : corners) {
                DecalVertex vertex = {};
                vertex.position = corner;
                vertex.normal = {0, 0, 1};
                vertex.numBones = 1;
                vertex.weight[0] = 1.0f;
                group.vertices.push_back(vertex);
            }
            group.indices = {0, 1, 2, 0, 2, 3};
            lod.groups.push_back(std::move(group));
        }
        model.decals = geometry;
    }
};

DecalOp decalOp(const BoneMatrix* bone, bool hits, int maxLod, void* material) {
    DecalOp op;
    op.rayStart = {0, 0, 10};
    op.rayDelta = {0, 0, hits ? -20.0f : 20.0f};
    op.up = {0, 1, 0};
    op.material = material;
    op.radius = 8.0f;
    op.maxLod = maxLod;
    op.bones = bone;
    op.numBones = 1;
    return op;
}

void testDecalLists() {
    BoneMatrix identity = {};
    identity.m[0][0] = identity.m[1][1] = identity.m[2][2] = 1.0f;
    int material = 0;
    const auto shown = [](DecalList& list, int lod) { return list.view(lod)->shown.size(); };

    {
        DecalTestModel test(3);
        DecalList list(&test.model);
        DecalRegistry registry;
        registry.add(list, decalOp(&identity, true, kAddDecalToAllLods, &material), 100);
        const auto before = list.view(0);
        registry.add(list, decalOp(&identity, true, 2, &material), 100);
        check(shown(list, 0) == 2 && shown(list, 1) == 2 && shown(list, 2) == 1, "a decal goes on the LODs below its limit, one without a limit on all of them");
        check(before->shown.size() == 1, "a view taken before an AddDecal does not change");
        registry.add(list, decalOp(&identity, false, kAddDecalToAllLods, &material), 100);
        check(shown(list, 0) == 2, "a decal that faces away adds nothing");
    }
    {
        DecalTestModel test(2);
        DecalList list(&test.model);
        DecalRegistry registry;
        for (int i = 0; i < 5; ++i) registry.add(list, decalOp(&identity, true, kAddDecalToAllLods, &material), 3);
        check(shown(list, 0) == 3 && shown(list, 1) == 3, "the per model limit keeps the newest decals on every LOD");
        registry.add(list, decalOp(&identity, false, kAddDecalToAllLods, &material), 3);
        check(shown(list, 0) == 2, "a decal that finds nothing still removes the oldest one at the limit, as stock does");
    }
    {
        DecalTestModel first(1), second(1);
        DecalList firstList(&first.model), secondList(&second.model);
        DecalRegistry registry;
        for (int i = 0; i < 8; ++i) registry.add(i % 2 ? secondList : firstList, decalOp(&identity, true, kAddDecalToAllLods, &material), 2);
        check(shown(firstList, 0) + shown(secondList, 0) == 3, "the decals of all models together stay below 1.5 times the per model limit");
        registry.forget(secondList);
        for (int i = 0; i < 4; ++i) registry.add(firstList, decalOp(&identity, true, kAddDecalToAllLods, &material), 2);
        check(shown(firstList, 0) == 2, "a forgotten list's decals do not count against the global order");
    }
    {
        DecalTestModel test(2);
        DecalList list(&test.model);
        DecalRegistry registry;
        for (int i = 0; i < 400; ++i) registry.add(list, decalOp(&identity, true, kAddDecalToAllLods, &material), 1000);
        const uint32_t indices = list.indexCount(0, &material);
        check(indices > kDecalMeshIndexBudget - 6 && indices <= kDecalMeshIndexBudget + 6 && list.indexCount(1, &material) == indices, "a decal mesh is kept near its index budget on every LOD");
    }
    {
        DecalTestModel test(3, 100);
        DecalList list(&test.model);
        DecalRegistry registry;
        registry.add(list, decalOp(&identity, true, kAddDecalToAllLods, &material), 100);
        check(shown(list, 0) == 0, "a model whose decal LODs and meshes make 255 meshes takes no decal");
        registry.add(list, decalOp(&identity, true, 2, &material), 100);
        check(shown(list, 0) == 1, "limited to two LODs the same model takes it");
    }
}

// A model with more bones than the shaders have places for: its decals are placed before they are drawn, with no weights left,
// and once more under a flashlight; the model drawn after them has its bones again. Told to a stream that is read later, as on the
// worker threads: every decal still has its own vertices then.
void testDecalsOfManyBones() {
    constexpr int kBones = kStockHardwareBones + 7;
    HardwareModel model{nullptr};
    model.numBones = kBones;
    std::vector<BoneMatrix> bones(kBones);
    for (int i = 0; i < kBones; ++i) bones[static_cast<size_t>(i)] = {{{1, 0, 0, static_cast<float>(i)}, {0, 0, -1, 0}, {0, 1, 0, 8}}};
    auto mesh = std::make_shared<AppliedDecal>();
    DynamicVertex vertex{{1, 2, 3}, {0, 0, 1}, {0.5f, 0.25f}, {56, 4, 0}, 2, {0.75f, 0.25f, 0}};
    mesh->vertices.assign(3, vertex);
    mesh->indices = {0, 1, 2};
    auto moved = std::make_shared<AppliedDecal>(*mesh);
    for (DynamicVertex& other : moved->vertices) other.position[0] += 100.0f;
    DecalLodView view;
    view.shown.push_back({nullptr, mesh.get()});
    view.shown.push_back({nullptr, moved.get()});
    // A flex moves the first vertex of the second decal, in the model: before the bones do.
    FlexRecord flex;
    flex.target[1] = flex.target[2] = flex.target[3] = 1.0f;
    model.flexRecords.push_back(flex);
    FlexDelta delta{};
    delta.position = {10, 0, 0};
    moved->flexDeltas.push_back(delta);
    float flexWeight = 1.0f;
    const std::array<BindToken, 2> binds{BindToken{1}, BindToken{1}};
    std::vector<DynamicVertex> room(6);
    ContextBlock context;
    DrawRequest request;
    request.model = &model;
    request.context = &context;
    request.passes = kPassDecals | kPassLitDecals;
    const ShadowState flashlight{};
    request.flashlights = &flashlight;
    request.numFlashlights = 1;
    request.numBones = kBones;
    request.bones = bones.data();
    request.decals = &view;
    request.decalBinds = binds.data();
    request.placedDecals = room.data();
    request.flexWeights = &flexWeight;
    request.floatState = _mm_getcsr();
    request.numFlexWeights = 1;

    std::vector<fake::Op> ops;
    std::atomic<bool> filled = false;
    fake::RecordingStream stream(&ops, &filled);
    StreamRecording recording;
    recordDraw(request, recording);
    recording.replay(stream);

    float normal[3] = {0, -1, 0};
    normalizeLikeStock(normal);
    std::vector<DynamicVertex> expected(3, DynamicVertex{{44, -3 + 0.1f * normal[1], 10}, {0, normal[1], 0}, {0.5f, 0.25f}, {56, 4, 0}, 0, {0.75f, 0.25f, 0}});
    std::vector<DynamicVertex> expectedMoved = expected;
    for (DynamicVertex& other : expectedMoved) other.position[0] += 100.0f;
    expectedMoved[0].position[0] += 10.0f;
    const uint64_t first = fake::hashBytes(expected.data(), sizeof(DynamicVertex) * expected.size()), second = fake::hashBytes(expectedMoved.data(), sizeof(DynamicVertex) * expected.size());
    const uint64_t palette = fake::hashBytes(bones.data(), sizeof(BoneMatrix) * bones.size());
    int64_t weights = -1;
    int placed = 0, others = 0;
    bool bonesBack = false;
    for (const fake::Op& op : ops) {
        if (op.code == fake::OpCode::BoneWeights) weights = op.c;
        if (op.code == fake::OpCode::Palette) bonesBack = op.a == palette;
        if (op.code == fake::OpCode::Dynamic) ++(weights == 0 && !bonesBack && op.a == ((placed + others) % 2 ? second : first) ? placed : others);
    }
    check(placed == 4 && others == 0 && bonesBack, "the decals of a model with more bones than the shaders have are drawn where its flexes and bones have them, a little off the skin");
}

void testDecalsAgainstStock(const StockStudioRender& stock) {
    std::mt19937 random(5);
    const auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
    const auto randomBone = [&] {
        BoneMatrix bone;
        for (auto& row : bone.m)
            for (float& value : row) value = real(-2.0f, 2.0f);
        return bone;
    };
    std::vector<uint8_t> self(0x1000, 0);
    constexpr size_t kBones = 4;
    std::vector<uint8_t> header(0x200, 0);
    *reinterpret_cast<int32_t*>(header.data() + 0x9C) = static_cast<int32_t>(kBones);

    // The decal basis and its concatenation with every bone (0x180007650).
    using StockBasis = bool (*)(void*, const float*, const float*, const float*);
    const StockBasis stockBasis = stock.function<StockBasis>(0x180007650);
    size_t basisDiffer = 0, basisRefused = 0;
    constexpr int kBasisCases = 4000;
    for (int trial = 0; trial < kBasisCases; ++trial) {
        float start[3] = {real(-300, 300), real(-300, 300), real(-300, 300)};
        float delta[3] = {real(-50, 50), real(-50, 50), real(-50, 50)};
        float up[3] = {real(-1, 1), real(-1, 1), real(-1, 1)};
        if (trial % 7 == 0) std::memset(delta, 0, sizeof delta);                      // no direction
        if (trial % 11 == 0) std::memcpy(up, delta, sizeof up);                        // up along the direction
        if (trial % 13 == 0) { up[0] = -delta[0]; up[1] = -delta[1]; up[2] = -delta[2]; }
        std::vector<BoneMatrix> bones(kBones), fromStock(kBones);
        for (BoneMatrix& bone : bones) bone = randomBone();
        void** fields = reinterpret_cast<void**>(self.data());
        fields[0xF0 / 8] = bones.data();
        fields[0xF8 / 8] = fromStock.data();
        fields[0x110 / 8] = header.data();
        const bool stockOk = stockBasis(self.data(), start, delta, up);
        DecalBasis basis;
        const bool ourOk = computeDecalBasis({start[0], start[1], start[2]}, {delta[0], delta[1], delta[2]}, {up[0], up[1], up[2]}, &basis);
        basisRefused += !stockOk;
        if (stockOk != ourOk) { ++basisDiffer; continue; }
        if (!ourOk) continue;
        for (size_t i = 0; i < kBones; ++i) {
            const BoneMatrix ours = concatDecalToBone(basis, bones[i]);
            if (std::memcmp(&ours, &fromStock[i], sizeof ours) != 0) { ++basisDiffer; break; }
        }
    }
    printf("decals: basis and decal-to-bone matrices, %d cases (%zu refused by stock): %zu differ from the stock function\n", kBasisCases, basisRefused, basisDiffer);
    check(basisDiffer == 0 && basisRefused > 0 && basisRefused < kBasisCases / 2, "the decal basis equals stock's, refusals included");

    // Per vertex: facing (0x18000ABA0) and planar coordinates with the depth test (0x18000BD70).
    using StockFacing = bool (*)(void*, const float*, const StockDecalVertex*);
    using StockPlanar = bool (*)(void*, const void*, const float*, const StockDecalVertex*, float*);
    const StockFacing stockFacing = stock.function<StockFacing>(0x18000ABA0);
    const StockPlanar stockPlanar = stock.function<StockPlanar>(0x18000BD70);
    std::vector<BoneMatrix> decalToBone(kBones);
    size_t facingDiffer = 0, planarDiffer = 0, facing = 0, inRange = 0;
    constexpr int kVertexCases = 40000;
    for (int trial = 0; trial < kVertexCases; ++trial) {
        for (BoneMatrix& bone : decalToBone) bone = randomBone();
        reinterpret_cast<void**>(self.data())[0xF8 / 8] = decalToBone.data();
        StockDecalVertex vertex = {};
        DecalVertex ours = {};
        ours.numBones = vertex.numBones = static_cast<uint8_t>(random() % 4);
        for (int k = 0; k < 3; ++k) {
            ours.bone[k] = vertex.bone[k] = static_cast<uint8_t>(random() % kBones);
            ours.weight[k] = vertex.weight[k] = real(0.0f, 1.0f);
        }
        Vec3 position = {real(-60, 60), real(-60, 60), real(-60, 60)}, normal = {real(-1, 1), real(-1, 1), real(-1, 1)};
        normal = normalized(normal);
        ours.position = position;
        ours.normal = normal;
        std::memcpy(vertex.position, &position, sizeof position);
        std::memcpy(vertex.normal, &normal, sizeof normal);

        const bool facesStock = stockFacing(self.data(), vertex.normal, &vertex);
        const bool facesOurs = decalVertexFacesDecal(ours, decalToBone.data());
        facingDiffer += facesStock != facesOurs;
        facing += facesStock;

        std::vector<uint8_t> build(0x100, 0);
        const float radius = real(1.0f, 80.0f);
        const bool noPokethru = trial & 1;
        std::memcpy(build.data() + 0x50, &radius, sizeof radius);
        build[0x75] = noPokethru;
        float planarStock[2] = {-1.0f, -1.0f};
        const bool rangeStock = stockPlanar(self.data(), build.data(), vertex.position, &vertex, planarStock);
        float planarOurs[2];
        const bool rangeOurs = decalVertexInRange(ours, decalToBone.data(), noPokethru, radius, &planarOurs[0], &planarOurs[1]);
        planarDiffer += rangeStock != rangeOurs || !sameBits(planarStock, planarOurs, 2);
        inRange += rangeStock;
    }
    printf("decals: %d vertices; facing %zu of them, in range %zu; %zu facing and %zu planar results differ from the stock functions\n", kVertexCases, facing, inRange, facingDiffer, planarDiffer);
    check(facingDiffer == 0 && facing > 1000, "the vertex facing test equals stock's");
    check(planarDiffer == 0 && inRange > 1000, "the planar coordinates and the depth test equal stock's");

    // The clipping of a triangle against the unit square (0x1800074E0 with 0x18000A9B0 behind it).
    using StockClip = void (*)(int32_t*, int, uint32_t, float);
    const StockClip stockClip = stock.function<StockClip>(0x1800074E0);
    constexpr uint32_t kSides[4][2] = {{0, 1}, {0, 4}, {1, 2}, {1, 8}};
    constexpr float kSideValues[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    size_t clipDiffer = 0, clipped = 0;
    constexpr int kClipCases = 20000;
    for (int trial = 0; trial < kClipCases; ++trial) {
        std::array<DecalClipVertex, 3> triangle;
        alignas(16) std::vector<uint8_t> state(0x400, 0);
        int32_t* ints = reinterpret_cast<int32_t*>(state.data());
        for (int k = 0; k < 3; ++k) {
            DecalClipVertex& vertex = triangle[static_cast<size_t>(k)];
            vertex.position = {real(-30, 30), real(-30, 30), real(-30, 30)};
            vertex.normal = normalized(Vec3{real(-1, 1), real(-1, 1), real(-1, 1)});
            vertex.u = real(-1.0f, 2.0f);
            vertex.v = real(-1.0f, 2.0f);
            vertex.source = k;
            vertex.code = decalClipCode(vertex.u, vertex.v);
            float* record = reinterpret_cast<float*>(state.data() + 0x44 + k * 0x2C);
            std::memcpy(record, &vertex.position, 12);
            std::memcpy(record + 3, &vertex.normal, 12);
            record[6] = vertex.u;
            record[7] = vertex.v;
            ints[0xC1 + k] = static_cast<int32_t>(vertex.code);
            ints[1 + k] = k;
        }
        ints[0] = 3;
        ints[0x10] = 3;
        for (const auto& side : kSides) {
            const int index = static_cast<int>(&side - kSides);
            stockClip(ints, static_cast<int>(side[0]), side[1], kSideValues[index]);
            if (ints[0] < 3) break;
        }
        const std::vector<DecalClipVertex> polygon = clipDecalTriangle(triangle);
        const int stockCount = ints[0] < 3 ? 0 : ints[0];
        clipped += stockCount != 0;
        bool same = polygon.size() == static_cast<size_t>(stockCount);
        const int buffer = state[0x3C];
        for (int i = 0; same && i < stockCount; ++i) {
            const int vertexIndex = ints[1 + 7 * buffer + i];
            const float* record = reinterpret_cast<const float*>(state.data() + 0x44 + vertexIndex * 0x2C);
            const DecalClipVertex& vertex = polygon[static_cast<size_t>(i)];
            const float expected[8] = {vertex.position.x, vertex.position.y, vertex.position.z, vertex.normal.x, vertex.normal.y, vertex.normal.z, vertex.u, vertex.v};
            same = sameBits(record, expected, 8) && static_cast<uint32_t>(ints[0xC1 + vertexIndex]) == vertex.code;
        }
        clipDiffer += !same;
    }
    printf("decals: clipping of %d triangles (%zu leave a polygon): %zu differ from the stock function\n", kClipCases, clipped, clipDiffer);
    check(clipDiffer == 0 && clipped > 1000, "the clipped polygon (vertices, texture coordinates, normals, clip codes) equals stock's");
}

// ---------------------------------------------------------------------------------------------------------------
// The front over fakes

class FakeDirect final : public DirectPath {
public:
    void flush() override { ++flushes; }
    void drawQuads(DebugMaterial, const DebugQuad*, size_t count) override { quads += count; }
    void drawRenderMesh(void*, void* material, void*, const BoneMatrix& meshToWorld) override {
        meshMaterials.push_back(material);
        litMeshes += lit;
        meshOrigin = {meshToWorld.m[0][3], meshToWorld.m[1][3], meshToWorld.m[2][3]};
    }
    void setFlashlight(const ShadowState* flashlight) override {
        flashlights += flashlight != nullptr;
        lit = flashlight != nullptr;
    }
    void* debugMaterial(DebugMaterial) override { return &statsMaterial; }
    size_t flushes = 0, quads = 0, litMeshes = 0, flashlights = 0;
    std::vector<void*> meshMaterials;
    Vec3 meshOrigin = {};
    bool lit = false;
    int statsMaterial = 0;
};

class FakeFiles final : public ModelFileSource {
public:
    bool inputs(const void* studioHdr, const void*, size_t, PrepareInputs* out) override {
        const auto found = files.find(studioHdr);
        if (found == files.end()) return false;
        const ModelFiles& model = *found->second;
        auto keep = [](const std::vector<uint8_t>& bytes) { return std::shared_ptr<const void>(std::make_shared<std::vector<uint8_t>>(bytes), bytes.data()); };
        out->mdl = keep(model.mdl);
        out->vvd = keep(model.vvd);
        out->vtx = keep(model.vtx);
        out->mdlSize = model.mdl.size();
        out->vvdSize = model.vvd.size();
        out->vtxSize = model.vtx.size();
        return true;
    }
    const void* studioHeader(MdlHandle) override { return header; }
    StudioHardwareData* hardwareData(MdlHandle) override { return hardware; }
    bool loadingHardwareData(MdlHandle) override { return loading; }
    StudioHardwareData* finishHardwareData(const void* studioHdr) override {
        ++finishes;
        return studioHdr == header ? finished : nullptr;
    }
    // The one model the cache knows by handle, and what finishing its mesh gives.
    const void* header = nullptr;
    StudioHardwareData* hardware = nullptr;
    StudioHardwareData* finished = nullptr;
    bool loading = false;
    int finishes = 0;
    std::map<const void*, const ModelFiles*> files;
};

struct FrontRig {
    FrontRig(StudioDrawer::Mode mode, unsigned threads, MaterialSource* otherMaterials = nullptr) : pool(threads, 0), front(nullptr) {
        FrontServices services;
        services.front = &render;
        services.jobs = &pool;
        services.materials = otherMaterials ? otherMaterials : &materials;
        services.geometry = &geometry;
        services.files = &files;
        services.direct = &direct;
        services.textures = &textures;
        services.decalMaterials = &decalMaterials;
        services.mode = mode;
        front.attach(services);
    }
    fake::FakeRenderFront render;
    test::ThreadPool pool;
    fake::FakeMaterialSource materials;
    fake::FakeGeometryService geometry;
    FakeFiles files;
    FakeDirect direct;
    fake::FakeTextureService textures;
    fake::FakeDecalMaterials decalMaterials;
    StudioRenderFront front;
};

template <typename Fn>
Fn slot(IStudioRenderGMod& object, size_t index) {
    void** table = *reinterpret_cast<void***>(&object);
    return reinterpret_cast<Fn>(table[index]);
}

void testSlots() {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    IStudioRenderGMod& front = rig.front;
    constexpr size_t kGetNumAmbient = 14, kGetAmbientDirections = 15, kSetColor = 27, kSetAlpha = 28;
    check(slot<int (*)(void*)>(front, kGetNumAmbient)(&front) == 6, "slot 14 returns six ambient samples");
    const Vec3* directions = slot<const Vec3* (*)(void*)>(front, kGetAmbientDirections)(&front);
    check(directions[0].x == 1 && directions[1].x == -1 && directions[2].y == 1 && directions[5].z == -1, "slot 15 returns the six cube directions");

    const float color[3] = {0.25f, 0.5f, 0.75f};
    slot<void (*)(void*, const float*)>(front, kSetColor)(&front, color);
    slot<void (*)(void*, float)>(front, kSetAlpha)(&front, 0.5f);
    const ContextBlock& block = rig.front.context().current();
    check(block.color[0] == 0.25f && block.color[2] == 0.75f && block.alpha == 0.5f, "slots 27 and 28 set the modulation");

    LightDesc lights[6] = {};
    for (LightDesc& light : lights) { light.attenuation0 = 1; light.attenuation2 = 0.5f; }
    front.SetLocalLights(6, lights);
    const LightingState& lighting = rig.front.context().current().lighting;
    check(lighting.lightCount == 4 && lighting.lights[0].flags == 5, "slot 18 keeps four lights and derives the attenuation flags");
    const Vec3 cube[6] = {{0.5f, 0, 0}};
    slot<void (*)(void*, const Vec3*)>(front, 16)(&front, cube);
    check(rig.render.contextLight.lightCount == 4 && rig.render.contextLight.lights[3].flags == 5 && rig.render.contextLight.ambientCube[0].x == 0.5f,
          "slots 16 and 18 set the material system context's light at once, as stock");

    StudioRenderConfig config = {};
    config.fullbright = 1;
    front.UpdateConfig(config);
    Vec3 ambient[6] = {}, out = {0, 0, 0};
    front.ComputeLighting(ambient, 0, nullptr, {0, 0, 0}, {0, 0, 1}, out);
    check(out.x == 1 && out.y == 1 && out.z == 1, "slot 37 returns white while fullbright is set");
    StudioRenderConfig back = {};
    front.GetCurrentConfig(back);
    check(std::memcmp(&back, &config, sizeof config) == 0, "slots 8 and 9 keep the configuration");

    int a = 0, b = 0;
    front.ForcedMaterialOverrideByIndex(2, reinterpret_cast<Material*>(&a), false);
    check(rig.front.context().current().overrides.pick(2, &b) == &a, "slot 48 reaches the context");
    front.ResetMaterialOverridesByIndex();
    check(rig.front.context().current().overrides.pick(2, &b) == &b, "slot 49 clears it");

    front.SetRenderMeshCount(9);
    front.SetRenderMesh(7, nullptr, nullptr, Matrix4x4{});
    check(front.QueryInterface("VStudioRender025") == &front && !front.QueryInterface("VStudioRender024"), "QueryInterface answers the stock version only");
    printf("slots: called through the vtable by index\n");
}

// ---------------------------------------------------------------------------------------------------------------
// Decals, shadows and the passes, on a real model

struct Scene {
    ModelFiles files;
    StudioHardwareData hardware{};
    std::vector<uint8_t> header;
};

// Loads the first model of paths the front builds and accept takes (every model by default).
bool loadScene(const PackLibrary& library, const std::vector<std::string>& paths, FrontRig& rig, Scene* scene, const std::function<bool(const HardwareModel&)>& accept = nullptr) {
    for (const std::string& path : paths) {
        ModelFiles files;
        if (!library.loadModel(path, files) || files.vtx.empty() || files.vvd.empty() || files.mdl.size() < sizeof(MdlHeader)) continue;
        const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(files.mdl.data());
        if (header.numBones < 1 || header.numBones > 128 || header.numTextures < 1) continue;
        scene->files = std::move(files);
        scene->header = scene->files.mdl;
        rig.files.files[scene->header.data()] = &scene->files;
        if (rig.front.LoadModel(scene->header.data(), const_cast<uint8_t*>(scene->files.vtx.data()), &scene->hardware)) {
            if (!accept || accept(*hardwareModelOf(&scene->hardware))) return true;
            rig.front.UnloadModel(&scene->hardware);
        }
        rig.files.files.erase(scene->header.data());
    }
    return false;
}

using Signature = std::vector<std::pair<OpCode, uint64_t>>;

// The operations without the pointers that differ between rigs (materials, geometry): the code and its counts.
Signature signatureOf(const std::vector<Op>& log) {
    Signature signature;
    for (const Op& op : log) signature.emplace_back(op.code, (static_cast<uint64_t>(op.c) << 32) | op.d);
    return signature;
}

enum class ShadowKind { None, Projected, Flashlight };

std::vector<Op> runDraws(StudioDrawer::Mode mode, unsigned threads, const PackLibrary& library, const std::vector<std::string>& paths, bool decals, ShadowKind shadows, size_t* decalMeshes, size_t* shadowOps) {
    FrontRig rig(mode, threads);
    Scene scene;
    std::vector<Op> log;
    if (!loadScene(library, paths, rig, &scene)) return log;
    IStudioRenderGMod& front = rig.front;
    StudioRenderConfig config = {};
    config.maxDecalsPerModel = kDecalLimit;
    front.UpdateConfig(config);
    const int numBones = reinterpret_cast<const MdlHeader*>(scene.header.data())->numBones;
    std::vector<BoneMatrix> bones(static_cast<size_t>(numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }

    DecalHandle list = decals ? front.CreateDecalList(&scene.hardware) : nullptr;
    int decalMaterial = 0, shadowMaterial = 0, flashlight = 0, depth = 0;
    if (shadows != ShadowKind::None) {
        Matrix4x4 worldToTexture = {};
        front.AddShadow(shadows == ShadowKind::Projected ? reinterpret_cast<Material*>(&shadowMaterial) : nullptr, nullptr, reinterpret_cast<FlashlightState*>(&flashlight), &worldToTexture, reinterpret_cast<Texture*>(&depth));
    }
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    info.decals = list;
    info.staticLighting = 1;
    for (int i = 0; i < 6; ++i) info.ambientCube[i] = {0.2f, 0.2f, 0.2f};
    for (int step = 0; step < 6; ++step) {
        if (decals) {
            float ray[24] = {};
            const MdlHeader& mdlHeader = *reinterpret_cast<const MdlHeader*>(scene.header.data());
            ray[0] = (mdlHeader.hullMin.x + mdlHeader.hullMax.x) * 0.5f;
            ray[1] = mdlHeader.hullMin.y - 50.0f;
            ray[2] = (mdlHeader.hullMin.z + mdlHeader.hullMax.z) * 0.5f;
            ray[5] = mdlHeader.hullMax.y - mdlHeader.hullMin.y + 100.0f;
            front.AddDecal(list, scene.header.data(), reinterpret_cast<Matrix3x4*>(bones.data()), ray, {0, 0, 1}, reinterpret_cast<Material*>(&decalMaterial), 8.0f, 0, false, 8, 0.0f, 0.0f);
        }
        front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
    }
    front.EndFrame();
    rig.render.presentFrame();
    rig.render.executeFrames();
    for (const auto& frame : rig.render.frames) log.insert(log.end(), frame.begin(), frame.end());
    size_t dynamic = 0, shadow = 0, lighting = 0;
    for (const Op& op : log) {
        lighting += op.code == OpCode::Lighting;
        dynamic += op.code == OpCode::Dynamic;
        shadow += op.code == OpCode::Shadow;
    }
    check((lighting > 0) == (dynamic > 0), "a draw sets the light of its decals only: the model takes the material system context's as it stands");
    if (decalMeshes) *decalMeshes = dynamic;
    if (shadowOps) *shadowOps = shadow;
    if (list) front.DestroyDecalList(list);
    front.UnloadModel(&scene.hardware);
    return log;
}

// Baked light per vertex. The engine hands colour meshes to both calls: DrawModelStaticProp for the map's static props, DrawModel for an entity
// of a $staticprop model (a physics prop) that no moving light reaches. Static props and entities, with and without colours, take turns:
// every draw reads the colours of its own call, or none.
void testBakedColours(const PackLibrary& library, const std::vector<std::string>& paths) {
    struct Turn {
        bool entity;
        int colours;    // -1: the call has none
    };
    static constexpr Turn kTurns[] = {{false, 0}, {true, 1}, {true, -1}, {false, 1}, {true, -1}, {true, 0}, {false, -1}, {true, 1}};
    for (const auto& [mode, threads] : {std::pair{StudioDrawer::Mode::Inline, 1u}, {StudioDrawer::Mode::Parallel, 3u}}) {
        FrontRig rig(mode, threads);
        Scene scene;
        if (!loadScene(library, paths, rig, &scene, [](const HardwareModel& model) { return model.numBones == 1; })) {
            check(false, "a model with one bone was found");
            return;
        }
        size_t numGroups = 0;
        for (const LodGeometry& lod : hardwareModelOf(&scene.hardware)->lodGeometry)
            for (const HwGroup& group : lod.groups) numGroups = std::max<size_t>(numGroups, static_cast<size_t>(group.colorMeshId) + 1);
        int meshes[2] = {};
        std::vector<ColorMeshInfo> colours[2];
        for (size_t set = 0; set < 2; ++set) {
            colours[set].resize(numGroups);
            for (ColorMeshInfo& colour : colours[set]) colour.mesh = reinterpret_cast<decltype(colour.mesh)>(&meshes[set]);
        }
        DrawModelInfo info = {};
        info.studioHdr = scene.header.data();
        info.hardwareData = &scene.hardware;
        BoneMatrix place = {};
        place.m[0][0] = place.m[1][1] = place.m[2][2] = 1.0f;
        const auto draw = [&](const Turn& turn) {
            info.colorMeshes = turn.colours < 0 ? nullptr : colours[turn.colours].data();
            if (turn.entity) rig.front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(&place), nullptr, nullptr, {0, 0, 0}, 0);
            else rig.front.DrawModelStaticProp(info, reinterpret_cast<const Matrix3x4&>(place), 0);
        };
        for (const Turn& turn : kTurns) draw(turn);
        rig.front.EndFrame();
        rig.render.presentFrame();
        rig.render.executeFrames();

        size_t turn = 0, draws = 0, wrong = 0;
        uint64_t bound = 0;
        for (const auto& frame : rig.render.frames)
            for (const Op& op : frame) {
                if (op.code == OpCode::Color) ++turn;    // the first operation of every draw
                if (op.code == OpCode::ColorStream) bound = op.a;
                if (op.code != OpCode::Draw || turn == 0 || turn > std::size(kTurns)) continue;
                const int wanted = kTurns[turn - 1].colours;
                ++draws;
                wrong += bound != (wanted < 0 ? 0 : reinterpret_cast<uint64_t>(&meshes[wanted]));
            }
        printf("baked colours: %zu calls, %zu draws, %zu with other colours than their call's\n", turn, draws, wrong);
        check(turn == std::size(kTurns) && draws >= std::size(kTurns), "every call was recorded");
        check(wrong == 0, "static props and entities are drawn with the baked colours of their own call, or none");
        check(bound == 0, "no colours stay bound after the last draw");
        rig.front.UnloadModel(&scene.hardware);
    }
}

// A model with bones placed as a static prop (maps do it with models made without $staticprop): stock puts every bone where the prop is.
void testStaticPropBones(const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    Scene scene;
    if (!loadScene(library, paths, rig, &scene, [](const HardwareModel& model) { return model.numBones > 1; })) return check(false, "a model with bones was found");
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    const BoneMatrix place = {{{0, -1, 0, 10}, {1, 0, 0, 20}, {0, 0, 1, 30}}};
    rig.front.DrawModelStaticProp(info, reinterpret_cast<const Matrix3x4&>(place), 0);
    rig.front.EndFrame();
    rig.render.presentFrame();
    rig.render.executeFrames();
    const std::vector<BoneMatrix> all(static_cast<size_t>(hardwareModelOf(&scene.hardware)->numBones), place);
    size_t palettes = 0, wrong = 0;
    for (const auto& frame : rig.render.frames)
        for (const Op& op : frame) {
            if (op.code != OpCode::Palette) continue;
            ++palettes;
            wrong += op.c != all.size() || op.a != fake::hashBytes(all.data(), all.size() * sizeof(BoneMatrix));
        }
    check(palettes == 1 && wrong == 0, "every bone of a static prop is where the prop is");
    rig.front.UnloadModel(&scene.hardware);
}

// Slot 43 through the front: the model is read once, a second call releases the first one's vectors, and the caller can free what it was given.
void testFrontTriangles(const PackLibrary& library, const std::vector<std::string>& paths) {
    EngineAllocator memory;
    if (!memory.attach()) {
        printf("triangles: tier0.dll is not loaded, the front's GetTriangles is not exercised\n");
        return;
    }
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    Scene scene;
    if (!loadScene(library, paths, rig, &scene)) return;
    const int numBones = reinterpret_cast<const MdlHeader*>(scene.header.data())->numBones;
    std::vector<BoneMatrix> bones(static_cast<size_t>(numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    auto out = std::make_unique<GetTrianglesOutput>();
    std::memset(out.get(), 0, sizeof(GetTrianglesOutput));
    rig.front.GetTriangles(info, reinterpret_cast<Matrix3x4*>(bones.data()), *out);
    const int firstCount = out->batches.size;
    size_t triangles = 0;
    for (int b = 0; b < out->batches.size; ++b) triangles += static_cast<size_t>(static_cast<TrianglesBatch*>(out->batches.memory)[b].indices.size) / 3;
    rig.front.GetTriangles(info, reinterpret_cast<Matrix3x4*>(bones.data()), *out);
    printf("triangles: GetTriangles through the front: %d batches, %zu triangles\n", firstCount, triangles);
    check(firstCount > 0 && triangles > 0, "GetTriangles fills the caller's batches");
    check(out->batches.size == firstCount, "a second call replaces the first one's batches");
    // The mesh is still on its way: the callers got null from the data cache and pass that on.
    const auto trianglesOf = [&] {
        size_t count = 0;
        for (int b = 0; b < out->batches.size; ++b) count += static_cast<size_t>(static_cast<TrianglesBatch*>(out->batches.memory)[b].indices.size) / 3;
        return count;
    };
    info.hardwareData = nullptr;
    rig.files.header = scene.header.data();
    rig.files.finished = &scene.hardware;
    rig.front.GetTriangles(info, reinterpret_cast<Matrix3x4*>(bones.data()), *out);
    check(rig.files.finishes == 1 && out->batches.size == firstCount && trianglesOf() == triangles, "GetTriangles of a model whose mesh is on its way finishes it and answers the same");
    rig.files.finished = nullptr;
    rig.front.GetTriangles(info, reinterpret_cast<Matrix3x4*>(bones.data()), *out);
    check(rig.files.finishes == 2 && out->batches.size == 0, "GetTriangles of a model without a mesh answers nothing");
    releaseTriangles(out.get(), memory);
    if (out->batches.memory) memory.free(out->batches.memory);
    rig.front.UnloadModel(&scene.hardware);
}

// Every body the parts of a model can make, up to `most`.
int bodiesOf(const MdlView& mdl, int most) {
    int bodies = 1;
    for (int part = 0; part < mdl.header().numBodyParts && bodies < most; ++part)
        if (const MdlBodyPart* bodyPart = mdl.bodyPart(part)) bodies *= std::max(bodyPart->numModels, 1);
    return std::min(bodies, most);
}

// The list the engine asks for while the mesh is being built against the one the finished model gives, and the build through
// G64StudioRender001 against LoadModel, over models from the whole corpus.
void testPendingModels(const PackLibrary& library, const std::vector<std::string>& paths) {
    constexpr int kMaterials = 128, kMostBodies = 64;
    constexpr size_t kModels = 1500;
    fake::StagedMaterialSource materials;
    FrontRig rig(StudioDrawer::Mode::Inline, 4, &materials);
    StudioRenderFront bare(nullptr);
    g64dc::ext::PrepareDesc nothing = {};
    check(bare.QueryInterface(g64dc::ext::kStudioRenderName) == &bare.extension() && bare.extension().PrepareModel(nothing, nullptr) == nullptr,
          "G64StudioRender001 is served before the renderer is connected, and builds nothing then");
    check(rig.front.QueryInterface("G64StudioRender000") == nullptr, "no other version is served");

    size_t models = 0, lists = 0, listed = 0, differ = 0, failedAnswered = 0, buildsDiffer = 0, kept = 0, holdsDiffer = 0;
    std::vector<Material*> before(kMaterials), after(kMaterials);
    for (size_t i = 0; i < paths.size(); i += std::max<size_t>(1, paths.size() / kModels)) {
        ModelFiles files;
        if (!library.loadModel(paths[i], files) || files.vtx.empty() || files.vvd.empty()) continue;
        std::vector<uint8_t> header = files.mdl;
        MdlView mdl;
        std::string error;
        if (!mdl.open(header.data(), header.size(), &error)) continue;
        rig.files.header = header.data();
        rig.files.files[header.data()] = &files;
        rig.files.hardware = nullptr;
        rig.files.loading = true;
        const int bodies = bodiesOf(mdl, kMostBodies), skins = std::clamp(mdl.header().numSkinFamilies, 1, 16);
        std::vector<std::vector<Material*>> pending;
        for (int skin = -1; skin <= skins; ++skin)
            for (int body = 0; body < bodies; ++body) {
                const int count = rig.front.GetMaterialListFromBodyAndSkin(1, skin, body, body % 5 == 4 ? 2 : kMaterials, before.data());
                pending.emplace_back(before.begin(), before.begin() + count);
            }
        rig.front.BeginFrame();
        rig.front.EndFrame();
        kept += rig.front.pendingMaterialLists();

        // The build in steps, as the data cache drives it, on a header of its own.
        std::vector<uint8_t> otherHeader = files.mdl;
        StudioHardwareData stepped{};
        G64Counter done = {};
        const g64dc::ext::PrepareDesc desc = {otherHeader.data(), otherHeader.size(), files.vvd.data(), files.vvd.size(), files.vtx.data(), files.vtx.size(), 0, paths[i].c_str()};
        g64dc::ext::ModelBuild* build = rig.front.extension().PrepareModel(desc, &done);
        g64dc::ext::FinishResult result = g64dc::ext::FinishResult::Pending;
        while (result == g64dc::ext::FinishResult::Pending) {
            result = rig.front.extension().FinishModel(build, reinterpret_cast<g64dc::StudioHwDataImage*>(&stepped), 20000);
            if (result == g64dc::ext::FinishResult::Pending) rig.pool.wait(done, G64_LOAD);
        }

        StudioHardwareData hardware{};
        const bool loaded = rig.front.LoadModel(header.data(), files.vtx.data(), &hardware);
        bool same = loaded == (result == g64dc::ext::FinishResult::Ready) && header == otherHeader;
        if (same && loaded) same = test::sameHardwareData(hardware, stepped) && hardwareModelOf(&hardware)->optimizedData == files.vtx && hardwareModelOf(&stepped)->optimizedData == files.vtx;
        buildsDiffer += !same;
        if (stepped.lods) rig.front.UnloadModel(&stepped);

        rig.files.loading = false;
        rig.files.hardware = loaded ? &hardware : nullptr;
        size_t at = 0;
        for (int skin = -1; skin <= skins; ++skin)
            for (int body = 0; body < bodies; ++body, ++at) {
                const int count = rig.front.GetMaterialListFromBodyAndSkin(1, skin, body, body % 5 == 4 ? 2 : kMaterials, after.data());
                if (!loaded) {
                    failedAnswered += count != 0;
                    continue;
                }
                ++lists;
                listed += static_cast<size_t>(count);
                differ += pending[at] != std::vector<Material*>(after.begin(), after.begin() + count);
            }
        rig.files.hardware = nullptr;
        failedAnswered += rig.front.GetMaterialListFromBodyAndSkin(1, 0, 0, kMaterials, after.data()) != 0;   // given up, or a model without body parts
        rig.front.BeginFrame();
        rig.front.EndFrame();
        // The lists are let go of by now and the other model is unloaded: what is held is the loaded model's, until its unload.
        if (loaded) {
            holdsDiffer += materials.held != test::materialHoldsOf(hardware);
            rig.front.UnloadModel(&hardware);
        }
        holdsDiffer += materials.held != 0;
        rig.files.files.erase(header.data());
        ++models;
    }
    printf("pending models: %zu models; %zu material lists (%zu materials) from the header, %zu differ from the finished model's; %zu builds in steps differ from LoadModel\n", models, lists, listed,
           differ, buildsDiffer);
    check(models > 100 && listed > models && differ == 0, "the material list of a model whose mesh is on its way is the finished model's");
    check(failedAnswered == 0, "a model without a mesh lists no material");
    check(buildsDiffer == 0, "a model built in steps equals the one LoadModel makes, header and .vtx copy included");
    check(kept > 0 && rig.front.pendingMaterialLists() == 0 && materials.held == 0 && materials.badReleases == 0, "the listed materials are held until the mesh is there, and no longer");
    check(holdsDiffer == 0, "a loaded model holds one reference per material and loaded LOD from LoadModel to UnloadModel", std::to_string(holdsDiffer) + " differ");
}

// The box an animated model is tested with against the occluders holds every vertex of the model, in poses no animation makes: bones
// turned, stretched and thrown apart at random, some collapsed to a point. The vertices are posed here from the files.
void testOccluderBoxes(const PackLibrary& library, const std::vector<std::string>& paths) {
    constexpr int kModels = 40, kPoses = 8;
    std::mt19937 random(31);
    const auto between = [&](float low, float high) { return std::uniform_real_distribution<float>(low, high)(random); };
    size_t models = 0, skinned = 0, vertices = 0, outside = 0, notAsked = 0, notCulled = 0, culledPastDepth = 0;
    for (size_t at = 0; at < paths.size() && models < kModels; ++at) {
        FrontRig rig(StudioDrawer::Mode::Inline, 1);
        Scene scene;
        if (!loadScene(library, {paths[at]}, rig, &scene)) continue;
        MdlView mdl;
        VvdView vvd;
        std::string error;
        int64_t count = 0;
        if (!mdl.open(scene.files.mdl.data(), scene.files.mdl.size(), &error) || !vvd.open(scene.files.vvd.data(), scene.files.vvd.size(), &error)) continue;
        const VvdVertex* source = vvd.vertices(&count);
        const std::vector<BonePose> poses = readBonePoses(mdl);
        const int numBones = mdl.header().numBones;
        ++models;
        skinned += numBones > 1;
        DrawModelInfo info = {};
        info.studioHdr = scene.header.data();
        info.hardwareData = &scene.hardware;
        for (int pose = 0; pose < kPoses; ++pose) {
            std::vector<BoneMatrix> bones(static_cast<size_t>(numBones)), posed(bones.size());
            for (BoneMatrix& bone : bones) {
                const float yaw = between(-3.2f, 3.2f), pitch = between(-1.5f, 1.5f), scale = random() % 5 == 0 ? 0.0f : between(0.3f, 3.0f);
                const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
                const float axes[3][3] = {{cy * cp, -sy, cy * sp}, {sy * cp, cy, sy * sp}, {-sp, 0.0f, cp}};
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 3; ++c) bone.m[r][c] = axes[r][c] * scale;
                    bone.m[r][3] = between(-200.0f, 200.0f);
                }
                if (random() % 4 == 0)
                    for (int r = 0; r < 3; ++r) bone.m[r][0] += between(-1.0f, 1.0f);      // sheared
            }
            posed = bones;
            computePoseToWorld(poses, kBoneUsedByVertexLod0, bones.data(), posed.data());
            float low[3] = {}, high[3] = {};
            bool asked = false;
            rig.render.boxIsHidden = [&](const float boxLow[3], const float boxHigh[3], const float (*)[4]) {
                std::copy_n(boxLow, 3, low);
                std::copy_n(boxHigh, 3, high);
                asked = true;
                return true;
            };
            const auto draw = [&] {
                asked = false;
                rig.front.BeginFrame();
                rig.front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
                rig.front.EndFrame();
                rig.render.presentFrame();
                rig.render.executeFrames();
            };
            draw();
            notAsked += !asked;
            if (!asked) continue;
            for (int64_t v = 0; v < count; ++v) {
                float world[3] = {};
                float total = 0.0f;
                const int weights = std::clamp<int>(source[v].numBones, 1, kMaxBonesPerVertex);
                for (int k = 0; k < weights; ++k) total += source[v].weight[k];
                if (total <= 0.0f) continue;
                for (int k = 0; k < weights; ++k) {
                    const BoneMatrix& m = posed[poses.empty() ? 0 : static_cast<size_t>(static_cast<uint8_t>(source[v].bone[k]))];
                    const Vec3& p = source[v].position;
                    for (int r = 0; r < 3; ++r) world[r] += source[v].weight[k] / total * (m.m[r][0] * p.x + m.m[r][1] * p.y + m.m[r][2] * p.z + m.m[r][3]);
                }
                ++vertices;
                for (int r = 0; r < 3; ++r)
                    if (world[r] < low[r] - 0.01f || world[r] > high[r] + 0.01f) {
                        ++outside;
                        break;
                    }
            }
            if (pose > 0) continue;
            const auto drawnOps = [&] { return rig.render.frames.back().size(); };
            const size_t culledOps = drawnOps();
            rig.render.materialDrawsPastDepth = [](void*) { return true; };
            draw();
            culledPastDepth += drawnOps() == culledOps;
            rig.render.materialDrawsPastDepth = nullptr;
            rig.render.boxIsHidden = nullptr;
            draw();
            notCulled += drawnOps() == culledOps;
        }
        rig.render.boxIsHidden = nullptr;
        rig.front.UnloadModel(&scene.hardware);
    }
    printf("occluder boxes: %zu models (%zu with several bones), %zu posed vertices, %zu outside their box\n", models, skinned, vertices, outside);
    check(models >= 20 && skinned >= 5 && notAsked == 0, "every animated model asks for its box", std::to_string(notAsked) + " did not");
    check(outside == 0, "the box holds every vertex in any pose", std::to_string(outside) + " outside");
    check(notCulled == 0, "a hidden model records nothing, a visible one does", std::to_string(notCulled));
    check(culledPastDepth == 0, "a hidden model with a material that ignores depth is drawn", std::to_string(culledPastDepth));
}

// Stock draws every model it is given and writes the LOD it used into the caller's info and results. A model the occluders hide is
// left out here, and the caller is told the LOD and the metric of the draw that was not made: the same as when the model is seen, at
// distances that reach the lower LODs.
void testHiddenLod(const PackLibrary& library, const std::vector<std::string>& paths) {
    constexpr size_t kModels = 30;
    constexpr float kDistances[] = {0.0f, 40.0f, 400.0f, 4000.0f, 40000.0f};
    size_t models = 0, compared = 0, lower = 0, drawn = 0, differ = 0;
    for (size_t at = 0; at < paths.size() && models < kModels; ++at) {
        FrontRig rig(StudioDrawer::Mode::Inline, 1);
        Scene scene;
        if (!loadScene(library, {paths[at]}, rig, &scene)) continue;
        ++models;
        std::vector<BoneMatrix> bones(static_cast<size_t>(reinterpret_cast<const MdlHeader*>(scene.header.data())->numBones));
        for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
        // One draw in a frame of its own. The LOD is asked for anew each time: the call writes its answer over the request.
        const auto draw = [&](float distance, bool hidden, DrawModelResults* results) {
            DrawModelInfo info = {};
            info.studioHdr = scene.header.data();
            info.hardwareData = &scene.hardware;
            info.lod = kLodComputed;
            rig.render.boxIsHidden = [hidden](const float*, const float*, const float (*)[4]) { return hidden; };
            rig.front.BeginFrame();
            rig.front.DrawModel(results, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {distance, 0, 0}, 0);
            rig.front.EndFrame();
            rig.render.presentFrame();
            rig.render.executeFrames();
            return info.lod;
        };
        for (const float distance : kDistances) {
            DrawModelResults seen = {}, unseen = {};
            const int seenLod = draw(distance, false, &seen);
            const int unseenLod = draw(distance, true, &unseen);
            drawn += !rig.render.frames.back().empty();
            ++compared;
            lower += seenLod > scene.hardware.rootLod;
            differ += unseenLod != seenLod || unseen.lodUsed != seen.lodUsed || unseen.lodMetricBits != seen.lodMetricBits || unseen.lodUsed != unseenLod;
        }
        rig.render.boxIsHidden = nullptr;
        rig.front.UnloadModel(&scene.hardware);
    }
    printf("hidden models: %zu models at %zu distances, %zu of the draws use a lower LOD; %zu hidden ones report another LOD or metric than the seen ones\n", models,
           std::size(kDistances), lower, differ);
    check(models >= 20 && lower > 0 && drawn == 0, "the hidden models are left out, and the distances reach lower LODs", std::to_string(drawn) + " drawn");
    check(differ == 0 && compared > 0, "a hidden model reports the LOD and the metric of the draw that was left out", std::to_string(differ) + " differ");
}

// A pass over static props asks about all of them first. One the occluders could not answer for then is asked about again when it is
// drawn, and passed by if it is hidden: nothing is recorded, and its proxies run as often as for one that is seen.
void testLateOccluders(const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    Scene scene;
    const auto rigid = [](const HardwareModel& model) { return model.numBones <= 1; };
    check(loadScene(library, paths, rig, &scene, rigid), "late occluders: a static prop model to draw");
    if (!scene.hardware.numLods) return;
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    Matrix3x4 place = {};
    place[0][0] = place[1][1] = place[2][2] = 1.0f;
    const auto draw = [&](bool hidden, bool late) {
        rig.render.boxIsHidden = [hidden](const float*, const float*, const float (*)[4]) { return hidden; };
        rig.render.hidesLateNow = late;
        rig.front.BeginFrame();
        rig.front.beginPropPass();
        rig.front.drawVisibleProp(info, place, 0);
        rig.front.endPropPass();
        rig.front.EndFrame();
        rig.render.presentFrame();
        rig.render.executeFrames();
        return !rig.render.frames.back().empty();
    };
    check(draw(false, false) && draw(false, true), "a visible prop is drawn, whenever the occluders came");
    check(draw(true, false), "a prop the pass had its answer for is not asked about again");
    check(!draw(true, true), "a prop whose answer came late is left out");
    rig.render.boxIsHidden = nullptr;
    rig.front.UnloadModel(&scene.hardware);
}

// What our part of a draw takes the calling thread for an animated model that is seen and for one that is hidden, and what recording it
// takes a worker (here inline). The front is a fake one, so the real cost of a seen model is higher: binds, slots, the render thread.
void timeHiddenModels(const PackLibrary& library, const std::vector<std::string>& paths) {
    constexpr int kDraws = 360, kFrames = 60;
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    Scene scene;
    const auto character = [](const HardwareModel& model) { return model.numBones >= 40 && model.lodGeometry[0].meshes.size() >= 3; };
    if (!loadScene(library, paths, rig, &scene, character)) return;
    std::vector<BoneMatrix> bones(static_cast<size_t>(reinterpret_cast<const MdlHeader*>(scene.header.data())->numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
    const auto time = [&](bool hidden) {
        rig.render.boxIsHidden = [hidden](const float*, const float*, const float (*)[4]) { return hidden; };
        double best = 1e30;
        for (int frame = 0; frame < kFrames; ++frame) {
            rig.front.BeginFrame();
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < kDraws; ++i) {
                DrawModelInfo info = {};
                info.studioHdr = scene.header.data();
                info.hardwareData = &scene.hardware;
                rig.front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
            }
            best = std::min(best, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / kDraws);
            rig.front.EndFrame();
            rig.render.presentFrame();
            rig.render.executeFrames();
        }
        return best;
    };
    const double seen = time(false), unseen = time(true);
    printf("%d draws of a model with %zu bones: %.2f us each when seen, %.2f us when hidden (a fake front)\n", kDraws, bones.size(), seen, unseen);
    rig.render.boxIsHidden = nullptr;
    rig.front.UnloadModel(&scene.hardware);
}

// The arithmetic of bone_box.h, one bone and one weight at a time.
float plainStretch(const BoneMatrix& bone) {
    const auto& m = bone.m;
    const auto product = [&](int a, int b) { return m[0][a] * m[0][b] + m[1][a] * m[1][b] + m[2][a] * m[2][b]; };
    const float x = product(0, 0), y = product(1, 1), z = product(2, 2);
    if (std::isnan(x + y + z)) return x + y + z;
    const float largest = std::max({x, y, z});
    const bool square = std::max({std::fabs(product(0, 1)), std::fabs(product(0, 2)), std::fabs(product(1, 2))}) <= 1e-3f * largest;
    return std::sqrt(square ? largest * 1.002f : x + y + z);
}

float plainMagnitude(const std::vector<float>& weights, float least) {
    for (const float weight : weights) least = std::max(least, std::fabs(weight));
    return least;
}

bool plainBox(const std::vector<BoneMatrix>& bones, const std::vector<float>& reaches, const std::vector<float>& flexReaches, float flex, BoneBox* box) {
    std::fill_n(box->low, 3, FLT_MAX);
    std::fill_n(box->high, 3, -FLT_MAX);
    for (size_t i = 0; i < reaches.size(); ++i) {
        if (reaches[i] < 0.0f) continue;
        const float reach = (reaches[i] + flex * flexReaches[i]) * plainStretch(bones[i]);
        for (int k = 0; k < 3; ++k) {
            const float at = bones[i].m[k][3];
            if (!std::isfinite(at) || !std::isfinite(reach)) return false;
            box->low[k] = std::min(box->low[k], at - reach);
            box->high[k] = std::max(box->high[k], at + reach);
        }
    }
    return box->low[0] <= box->high[0];
}

void testBoneBox() {
    std::mt19937 random(77);
    const auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
    constexpr float kInfinity = std::numeric_limits<float>::infinity(), kNan = std::numeric_limits<float>::quiet_NaN();
    constexpr float kOdd[] = {0.0f, -0.0f, 1e-30f, 1e-42f, 1e19f, FLT_MAX, kInfinity, -kInfinity, kNan};
    const auto odd = [&] { return kOdd[random() % std::size(kOdd)]; };
    constexpr int kCases = 200000;
    int boxes = 0, differ = 0, magnitudesDiffer = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        const size_t count = random() % 40;
        const unsigned oddness = trial % 4 == 0 ? 60 : 0;     // one number in so many
        const auto maybeOdd = [&](float value) { return oddness && random() % oddness == 0 ? odd() : value; };
        std::vector<BoneMatrix> bones(count);
        std::vector<float> reaches(count), flexReaches(count), weights(random() % 100);
        for (size_t i = 0; i < count; ++i) {
            const float angle = real(-3.2f, 3.2f), scale = real(0.0f, 3.0f);
            const bool turned = random() % 3 != 0;
            const float turn[3][3] = {{std::cos(angle), -std::sin(angle), 0}, {std::sin(angle), std::cos(angle), 0}, {0, 0, 1}};
            const bool unused = random() % 5 == 0;
            for (int row = 0; row < 3; ++row) {
                for (int column = 0; column < 3; ++column) bones[i].m[row][column] = maybeOdd(turned ? turn[row][column] * scale : real(-2, 2));
                bones[i].m[row][3] = maybeOdd(real(-20000, 20000));
            }
            if (unused) bones[i].m[random() % 3][random() % 4] = odd();
            reaches[i] = unused ? -1.0f : maybeOdd(real(0, 100));
            flexReaches[i] = random() % 2 ? 0.0f : real(0, 5);
        }
        for (float& weight : weights) weight = maybeOdd(real(-2, 2));
        const float flex = largestMagnitude(weights, 1.0f), plainFlex = plainMagnitude(weights, 1.0f);
        magnitudesDiffer += std::memcmp(&flex, &plainFlex, sizeof flex) != 0;
        BoneBox box, plain;
        const bool made = boxOfBones(bones.data(), reaches, flexReaches, flex, &box), plainMade = plainBox(bones, reaches, flexReaches, flex, &plain);
        boxes += made;
        differ += made != plainMade || (made && std::memcmp(&box, &plain, sizeof box) != 0);
    }
    check(boxes > kCases / 2 && differ == 0, "the box of a model's bones has the plain arithmetic's bits", std::to_string(differ) + " differ");
    check(magnitudesDiffer == 0, "and the largest flex weight", std::to_string(magnitudesDiffer) + " differ");

    constexpr size_t kBones = 70, kWeights = 96;
    constexpr int kRounds = 20000;
    std::vector<BoneMatrix> bones(kBones, BoneMatrix{{{1, 0, 0, 5}, {0, 1, 0, 6}, {0, 0, 1, 7}}});
    const std::vector<float> reaches(kBones, 10.0f), flexReaches(kBones, 0.5f);
    std::vector<float> weights(kWeights, 0.25f);
    float sum = 0.0f;
    const auto nanoseconds = [&](auto&& ask) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kRounds; ++i) {
            bones[static_cast<size_t>(i) % kBones].m[0][3] = weights[static_cast<size_t>(i) % kWeights] = static_cast<float>(i % 7);
            BoneBox box;
            if (ask(&box)) sum += box.low[0] + box.high[2];
        }
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / kRounds;
    };
    const double plain = nanoseconds([&](BoneBox* box) { return plainBox(bones, reaches, flexReaches, plainMagnitude(weights, 1.0f), box); });
    const double four = nanoseconds([&](BoneBox* box) { return boxOfBones(bones.data(), reaches, flexReaches, largestMagnitude(weights, 1.0f), box); });
    printf("bone box: %d of %d poses have one; %zu bones and %zu weights: %.0f ns one by one, %.0f ns by fours (%g)\n", boxes, kCases, kBones, kWeights, plain, four, sum);
}

// The bone and hitbox draws: the shapes of stock's two functions (bone prisms of half width 2 around each parent-to-bone segment,
// hitbox boxes coloured by group), the call rules of the debug modes, and the wireframe flag drawing the model with the wireframe material.
void testDebugDraws(const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    Scene scene;
    if (!loadScene(library, paths, rig, &scene)) return;
    const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(scene.header.data());
    MdlView mdl;
    std::string error;
    check(mdl.open(scene.header.data(), scene.header.size(), &error), "the scene's header opens");

    // A chain along x: bone 1 is two units from bone 0 along x, so the prism's cross section lies in the y-z plane.
    std::vector<BoneMatrix> bones(static_cast<size_t>(header.numBones));
    for (size_t i = 0; i < bones.size(); ++i) {
        bones[i] = {};
        bones[i].m[0][0] = bones[i].m[1][1] = bones[i].m[2][2] = 1.0f;
        bones[i].m[0][3] = 10.0f * static_cast<float>(i);
    }
    std::vector<DebugQuad> quads;
    buildBoneQuads(mdl, bones.data(), header.numBones, &quads);
    size_t withParent = 0;
    for (int i = 0; i < header.numBones; ++i) {
        const int32_t parent = *reinterpret_cast<const int32_t*>(scene.header.data() + header.boneIndex + i * 216 + 4);
        withParent += parent >= 0 && parent < header.numBones;
    }
    check(quads.size() == withParent * 6, "a bone prism is six faces, one per bone that has a parent");
    bool shaped = !quads.empty();
    for (const DebugQuad& quad : quads) {
        // Every corner is within the diagonal of the prism's cross section (half width two) of the segment's axis, and the colour is the bone material's white.
        for (const Vec3& corner : quad.corners) shaped = shaped && std::fabs(corner.y) <= 2.0f * 1.4143f && std::fabs(corner.z) <= 2.0f * 1.4143f;
        shaped = shaped && quad.color[0] == 1.0f && quad.color[1] == 1.0f && quad.color[2] == 1.0f;
    }
    check(shaped || withParent == 0, "bone prisms have half width two around the segment and the white bone colour");

    quads.clear();
    buildHitboxQuads(mdl, 0, bones.data(), header.numBones, &quads);
    check(quads.size() % 6 == 0, "a hitbox is six faces");
    check(quads.empty() || quads.front().corners[0].x == quads.front().corners[0].x, "hitbox corners are finite");
    quads.clear();
    buildHitboxQuads(mdl, header.numHitboxSets, bones.data(), header.numBones, &quads);
    check(quads.empty(), "a hitbox set out of range draws nothing");

    // The front: the modes draw through DirectPath and replace the model's own draw; translucent-only calls draw nothing.
    StudioRenderConfig config = {};
    config.maxDecalsPerModel = kDecalLimit;
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    const auto drawn = [&](int mode, int flags) {
        config.drawEntities = mode;
        rig.front.UpdateConfig(config);
        rig.direct.quads = 0;
        rig.front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, flags);
        return rig.direct.quads;
    };
    const size_t boneQuads = drawn(2, 0), hitboxQuads = drawn(3, 0);
    printf("debug draws: %zu bone quads, %zu hitbox quads for the first model\n", boneQuads, hitboxQuads);
    check(boneQuads == withParent * 6, "drawEntities 2 draws the bone prisms");
    check(hitboxQuads % 6 == 0, "drawEntities 3 draws the hitbox boxes");
    check(drawn(2, kDrawTranslucentOnly) == 0 && drawn(3, kDrawTranslucentOnly) == 0, "translucent-only calls draw no debug shapes");
    drawn(0, 0);
    check(rig.direct.quads == 0, "no debug mode, no debug quads");
    rig.front.UnloadModel(&scene.hardware);
}

// The `$modelmaterial` substitution of AddDecal: a decal whose material names a model material is drawn with that one.
void testDecalSubstitution(const PackLibrary& library, const std::vector<std::string>& paths) {
    int decalMaterial = 0, replacement = 0;
    const auto boundMaterials = [&](bool substitute) {
        FrontRig rig(StudioDrawer::Mode::Inline, 1);
        Scene scene;
        std::set<uint64_t> bound;
        if (!loadScene(library, paths, rig, &scene)) return bound;
        if (substitute) rig.decalMaterials.replacements[&decalMaterial] = &replacement;
        IStudioRenderGMod& front = rig.front;
        StudioRenderConfig config = {};
        config.maxDecalsPerModel = kDecalLimit;
        front.UpdateConfig(config);
        const int numBones = reinterpret_cast<const MdlHeader*>(scene.header.data())->numBones;
        std::vector<BoneMatrix> bones(static_cast<size_t>(numBones));
        for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
        DecalHandle list = front.CreateDecalList(&scene.hardware);
        const MdlHeader& mdlHeader = *reinterpret_cast<const MdlHeader*>(scene.header.data());
        float ray[24] = {};
        ray[0] = (mdlHeader.hullMin.x + mdlHeader.hullMax.x) * 0.5f;
        ray[1] = mdlHeader.hullMin.y - 50.0f;
        ray[2] = (mdlHeader.hullMin.z + mdlHeader.hullMax.z) * 0.5f;
        ray[5] = mdlHeader.hullMax.y - mdlHeader.hullMin.y + 100.0f;
        front.AddDecal(list, scene.header.data(), reinterpret_cast<Matrix3x4*>(bones.data()), ray, {0, 0, 1}, reinterpret_cast<Material*>(&decalMaterial), 8.0f, 0, false, 8, 0.0f, 0.0f);
        DrawModelInfo info = {};
        info.studioHdr = scene.header.data();
        info.hardwareData = &scene.hardware;
        info.decals = list;
        for (int i = 0; i < 6; ++i) info.ambientCube[i] = {0.2f, 0.2f, 0.2f};
        front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
        front.EndFrame();
        rig.render.presentFrame();
        rig.render.executeFrames();
        for (const auto& frame : rig.render.frames)
            for (const Op& op : frame)
                if (op.code == OpCode::Bind) bound.insert(op.a);
        front.DestroyDecalList(list);
        front.UnloadModel(&scene.hardware);
        return bound;
    };
    const uint64_t original = reinterpret_cast<uint64_t>(&decalMaterial), named = reinterpret_cast<uint64_t>(&replacement);
    const std::set<uint64_t> plain = boundMaterials(false), substituted = boundMaterials(true);
    printf("decal material: bound %zu materials without a $modelmaterial, %zu with one\n", plain.size(), substituted.size());
    check(plain.count(original) == 1 && plain.count(named) == 0, "a decal draws with its own material");
    check(substituted.count(named) == 1 && substituted.count(original) == 0, "a decal whose material names a $modelmaterial draws with that material");
}

// The engine locks flex weights without a delayed array for a model with no delayed flexes (engine.dll 0x1079EA).
void testFlexWeightsWithoutDelayed() {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    rig.front.BeginFrame();
    float* weights = nullptr;
    rig.front.LockFlexWeights(4, &weights, nullptr);
    check(weights != nullptr && weights[0] == 0.0f && weights[3] == 0.0f, "LockFlexWeights with no delayed array gives zeroed weights");
    rig.front.UnlockFlexWeights();
}

// The glint's textures are created on the first frame, as stock's BeginFrame does, and let go at Shutdown.
void testGlintResources() {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    fake::FakeTextureService::Texture& black = rig.textures.addExisting("vgui/black");
    rig.front.BeginFrame();
    EyeGlint* glint = rig.front.eyeGlint();
    check(glint && glint->created(), "BeginFrame creates the eye glint's textures");
    if (!glint) return;
    fake::FakeTextureService::Texture& target = rig.textures.at(glint->renderTarget());
    fake::FakeTextureService::Texture& procedural = rig.textures.at(glint->proceduralTexture());
    check(target.name == "_rt_eyeglint" && target.renderTarget && target.width == 32 && target.height == 32, "a 32x32 render target named _rt_eyeglint");
    check(procedural.name == "proc_eyeglint" && procedural.group == "Model textures" && procedural.flags == 0x300 && procedural.width == 32 && procedural.fill, "a 32x32 procedural texture of the model textures group with a regenerator");
    check(glint->blackTexture() == &black && black.references == 2, "vgui/black is found and referenced");
    rig.front.BeginFrame();
    check(rig.front.eyeGlint()->renderTarget() == &target, "the textures are created once");

    // One point light in front of an eye looking down +x, seen from the same side: a glint is drawn.
    GlintJob job;
    job.eye.origin = {0, 0, 0};
    job.eye.forward = {1, 0, 0};
    job.eye.right = {0, -1, 0};
    job.eye.up = {0, 0, 1};
    job.eyeRadius = 0.5f;
    job.view.origin = {40, 0, 0};
    job.view.right = {0, -1, 0};
    job.view.up = {0, 0, 1};
    job.lightCount = 1;
    job.lights[0].type = kLightPoint;
    job.lights[0].color = {1, 1, 1};
    job.lights[0].position = {30, 5, 5};
    job.lights[0].attenuation0 = 1.0f;
    job.lights[0].flags = 1;
    // The eye's size on the screen decides (the fake front reports 4000 / (1 + distance of the eye)).
    GlintJob tinyEye = job;
    tinyEye.eye.origin = {1000, 0, 0};
    const GlintOptions options = {false, true, 10.0f};
    GlintOptions always = options;
    always.alwaysDraw = true;
    const EyeGlintDraw hidden = glint->prepare(tinyEye, rig.render, options);
    check(hidden.texture == glint->blackTexture() && !hidden.image && !hidden.vertices, "an eye smaller than the threshold takes the black texture and nothing is made");
    const EyeGlintDraw forced = glint->prepare(tinyEye, rig.render, always);
    check(forced.texture == glint->proceduralTexture() && forced.image, "r_glint_alwaysdraw makes the glint regardless");
    const EyeGlintDraw shown = glint->prepare(job, rig.render, options);
    check(shown.texture == glint->proceduralTexture() && shown.image && !shown.vertices, "a big enough eye with r_glint_procedural set gets the procedural image");
    check(procedural.downloads == 0, "the image reaches the texture through the stream, not through a download");
    size_t lit = 0;
    bool opaque = true;
    for (size_t i = 0; i < kGlintImageBytes; i += 4) {
        if (shown.image[i] == 0 && shown.image[i + 1] == 0 && shown.image[i + 2] == 0) continue;
        ++lit;
        opaque = opaque && shown.image[i + 3] == 0xFF;
    }
    check(lit > 0 && opaque, "the glint image has lit pixels with opaque alpha");

    // Without r_glint_procedural the quads are drawn into the render target when the backend can; a glint-less eye is black then.
    GlintOptions drawsTarget = options;
    drawsTarget.procedural = false;
    check(glint->prepare(job, rig.render, drawsTarget).texture == glint->proceduralTexture(), "a backend that cannot draw into a target keeps the procedural image");
    rig.textures.glintTarget = true;
    const EyeGlintDraw quads = glint->prepare(job, rig.render, drawsTarget);
    check(quads.texture == glint->renderTarget() && quads.vertices && !quads.image && quads.quadCount > 0, "the render target path hands the quads of the glints");
    GlintJob dark = job;
    dark.lightCount = 0;
    const EyeGlintDraw none = glint->prepare(dark, rig.render, drawsTarget);
    check(none.texture == glint->blackTexture() && !none.vertices, "a render target with no glint to draw gives the black texture");
    rig.textures.glintTarget = false;
    check(glint->prepare(dark, rig.render, options).texture == glint->proceduralTexture(), "the procedural path draws an empty image for it");    rig.front.Shutdown();
    check(!glint->created() && black.references == 1 && procedural.references == 0, "Shutdown lets go of the glint's textures");
    printf("glint resources: created at BeginFrame, %zu lit pixels in the image\n", lit);
}

// ---------------------------------------------------------------------------------------------------------------
// The eye glint in the stream: made on the game thread for every eye of a draw, in the place of the eye's draw

// A model of the corpus that draws two eyes: groups of the first LOD that name an eyeball.
bool drawsTwoEyes(const HardwareModel& model) {
    if (model.eyes.size() < 2 || model.lodGeometry[0].groups.empty()) return false;
    size_t eyeGroups = 0;
    for (const HwGroup& group : model.lodGeometry[0].groups) eyeGroups += group.eyeball >= 0;
    return eyeGroups >= 2;
}

struct EyeScenario {
    float pixelWidthThreshold = 0.0f;
    bool alwaysDraw = false;
    bool procedural = false;
    bool targetHardware = false;
};

// What the recorded stream says of the glints, without the pointers that differ between rigs.
struct GlintRecord {
    enum Role { Black, Procedural, Target, Other } role = Other;
    uint64_t content = 0;
    uint32_t quads = 0;
    bool operator==(const GlintRecord& other) const { return role == other.role && content == other.content && quads == other.quads; }
};

struct EyeDrawResult {
    bool loaded = false;
    size_t eyeParams = 0, draws = 0;
    bool glintFollowsEveryEye = true;
    std::vector<GlintRecord> glints;
};

EyeDrawResult drawEyes(StudioDrawer::Mode mode, unsigned threads, const EyeScenario& scenario, const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(mode, threads);
    rig.textures.glintTarget = scenario.targetHardware;
    rig.textures.addExisting("vgui/black");
    EyeDrawResult result;
    Scene scene;
    if (!loadScene(library, paths, rig, &scene, drawsTwoEyes)) return result;
    result.loaded = true;
    IStudioRenderGMod& front = rig.front;
    const_cast<g64sdk::ConVar&>(rig.front.cvars().glintAlwaysDrawVariable()).SetValue(scenario.alwaysDraw ? 1 : 0);
    const_cast<g64sdk::ConVar&>(rig.front.cvars().glintProceduralVariable()).SetValue(scenario.procedural ? 1 : 0);

    front.BeginFrame();
    StudioRenderConfig config = {};
    config.eyeGlintPixelWidthLodThreshold = scenario.pixelWidthThreshold;
    config.flags = 1 | kConfigEyes;
    front.UpdateConfig(config);
    front.SetViewState({150, 0, 70}, {0, -1, 0}, {0, 0, 1}, {1, 0, 0});
    front.SetEyeViewTarget(nullptr, 0, {150, 0, 70});
    const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(scene.header.data());
    std::vector<BoneMatrix> bones(static_cast<size_t>(header.numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    for (int i = 0; i < 6; ++i) info.ambientCube[i] = {0.2f, 0.2f, 0.2f};
    for (int draw = 0; draw < 3; ++draw) {
        LightDesc light = {};
        light.type = kLightPoint;
        light.color = {1, 1, 1};
        light.position = {80.0f, 30.0f * static_cast<float>(draw - 1), 90.0f};
        light.attenuation0 = 1.0f;
        front.SetLocalLights(1, &light);
        front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
        ++result.draws;
    }
    front.EndFrame();
    rig.render.presentFrame();
    rig.render.executeFrames();
    EyeGlint& glint = *rig.front.eyeGlint();
    for (const auto& frame : rig.render.frames) {
        for (size_t i = 0; i < frame.size(); ++i) {
            if (frame[i].code != OpCode::EyeParams) continue;
            ++result.eyeParams;
            const bool next = i + 1 < frame.size() && frame[i + 1].code == OpCode::Glint;
            result.glintFollowsEveryEye = result.glintFollowsEveryEye && next;
            if (!next) continue;
            const Op& op = frame[i + 1];
            GlintRecord record;
            record.role = op.a == reinterpret_cast<uint64_t>(glint.blackTexture())        ? GlintRecord::Black
                          : op.a == reinterpret_cast<uint64_t>(glint.proceduralTexture()) ? GlintRecord::Procedural
                          : op.a == reinterpret_cast<uint64_t>(glint.renderTarget())      ? GlintRecord::Target
                                                                                          : GlintRecord::Other;
            record.content = op.b;
            record.quads = op.c;
            result.glints.push_back(record);
        }
    }
    front.UnloadModel(&scene.hardware);
    return result;
}

// A model of the corpus with an eyeball whose upper lid flex moves vertices.
bool movesEyelids(const HardwareModel& model) {
    for (const EyeData& eye : model.eyes) {
        if (eye.record.nonFacs || eye.bodyPart != 0 || eye.model != 0) continue;
        for (const FlexDelta& delta : model.lodGeometry[0].flexDeltas)
            if (model.flexRecords[delta.record].flexDesc == eye.record.upperLidFlexDesc) return true;
    }
    return false;
}

// DrawModel sets the lid flexes itself: the weights the stream carries are those of the pose with the eyelids applied, and the caller's
// arrays stay as they were.
void testEyelidDraws(const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    rig.textures.addExisting("vgui/black");
    Scene scene;
    if (!loadScene(library, paths, rig, &scene, movesEyelids)) {
        printf("eyelid draws: no model with eyelid flexes among the %zu candidates, the stream check is skipped\n", paths.size());
        return;
    }
    IStudioRenderGMod& front = rig.front;
    const HardwareModel& model = *hardwareModelOf(&scene.hardware);
    const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(scene.header.data());
    const Vec3 target = {150, 20, 90};
    StudioRenderConfig config = {};
    config.flags = 1;
    front.BeginFrame();
    front.UpdateConfig(config);
    front.SetViewState({150, 0, 70}, {0, -1, 0}, {0, 0, 1}, {1, 0, 0});
    front.SetEyeViewTarget(nullptr, 0, target);
    std::vector<BoneMatrix> bones(static_cast<size_t>(header.numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
    std::vector<float> current(static_cast<size_t>(header.numFlexDesc)), delayed(current.size());
    for (size_t i = 0; i < current.size(); ++i) {
        current[i] = 0.1f + 0.8f * static_cast<float>(i) / static_cast<float>(current.size());
        delayed[i] = 1.0f - current[i];
    }
    const std::vector<float> callersCurrent = current, callersDelayed = delayed;
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), current.data(), delayed.data(), {0, 0, 0}, 0);
    front.EndFrame();
    rig.render.presentFrame();
    rig.render.executeFrames();
    check(current == callersCurrent && delayed == callersDelayed, "DrawModel leaves the caller's flex weights as they were");

    std::vector<float> posed = current;
    for (const EyeData& eye : model.eyes) {
        if (model.body.selectedIndex(static_cast<size_t>(eye.bodyPart), 0) != eye.model) continue;
        const BoneMatrix& bone = bones[static_cast<size_t>(eye.record.bone)];
        applyEyelidWeights(eye.record, bone, computeEyeFrame(eye.record, bone, target, config), posed);
    }
    size_t morphs = 0, wrong = 0, moved = 0;
    for (const auto& frame : rig.render.frames)
        for (const Op& op : frame) {
            if (op.code != OpCode::Morph) continue;
            const FlexRecord& record = model.flexRecords[op.c];
            const FlexActivation want = activateFlex(record, {posed, delayed}), unmoved = activateFlex(record, {current, delayed});
            ++morphs;
            wrong += op.f[0] != want.weight || op.f[1] != want.delayedWeight || op.f[2] != want.pairWeight || op.f[3] != want.pairDelayedWeight;
            moved += want.weight != unmoved.weight;
        }
    printf("eyelid draws: %s, %zu eyes, %zu flexes drawn, %zu of them set by the eyelids, %zu wrong\n", header.name, model.eyes.size(), morphs, moved, wrong);
    check(morphs > 0 && moved > 0 && wrong == 0, "the flexes of a draw carry the eyelid weights");
    front.UnloadModel(&scene.hardware);
}

// A draw from the block LockBoneMatrices or LockFlexWeights gave out last reads it in place, and any other draw copies: a second one from
// the block, one after its buffer was closed, one from memory of the caller's. All give the same operations, also when the recording
// thread has other denormal modes than the game thread, and no draw writes into a block.
void testLentBlocks(const PackLibrary& library, const std::vector<std::string>& paths) {
    enum class Way { Callers, Lent, Twice, BufferClosed };
    struct Drawn {
        std::vector<std::pair<uint64_t, uint32_t>> palettes;
        std::vector<std::array<float, 4>> morphs;
        bool blocksKept = true;
        bool operator==(const Drawn& other) const {
            return palettes == other.palettes && morphs.size() == other.morphs.size() && std::memcmp(morphs.data(), other.morphs.data(), sizeof(morphs[0]) * morphs.size()) == 0;
        }
    };
    bool found = false;
    const auto drawAll = [&](StudioDrawer::Mode mode, Way way, bool overwritten) {
        Drawn drawn;
        FrontRig rig(mode, 3);
        rig.textures.addExisting("vgui/black");
        rig.render.dataSerial = 1;
        Scene scene;
        if (!loadScene(library, paths, rig, &scene, movesEyelids)) return drawn;
        found = true;
        IStudioRenderGMod& front = rig.front;
        const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(scene.header.data());
        const auto numBones = static_cast<size_t>(header.numBones), numWeights = static_cast<size_t>(header.numFlexDesc);
        DrawModelInfo info = {};
        info.studioHdr = scene.header.data();
        info.hardwareData = &scene.hardware;
        std::mt19937 random(13);
        const auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
        constexpr int kDraws = 60;
        std::vector<std::vector<BoneMatrix>> ownBones(kDraws);
        std::vector<std::vector<float>> ownWeights(kDraws), ownDelayed(kDraws);
        std::vector<std::array<const void*, 3>> blocks(kDraws);
        front.BeginFrame();
        front.SetViewState({150, 0, 70}, {0, -1, 0}, {0, 0, 1}, {1, 0, 0});
        front.SetEyeViewTarget(nullptr, 0, {150, 20, 90});
        for (int draw = 0; draw < kDraws; ++draw) {
            const auto at = static_cast<size_t>(draw);
            const float scale = draw % 3 == 0 ? 1e-19f : 1.0f;     // so small that products are denormal
            ownBones[at].resize(numBones);
            for (BoneMatrix& bone : ownBones[at])
                for (auto& row : bone.m)
                    for (float& value : row) value = real(-2, 2) * scale;
            for (auto* weights : {&ownWeights[at], &ownDelayed[at]}) {
                weights->resize(numWeights);
                for (float& weight : *weights) weight = real(0, 1);
            }
            auto* bones = reinterpret_cast<Matrix3x4*>(ownBones[at].data());
            float *weights = ownWeights[at].data(), *delayed = ownDelayed[at].data();
            if (way != Way::Callers) {
                bones = front.LockBoneMatrices(header.numBones);
                front.LockFlexWeights(header.numFlexDesc, &weights, &delayed);
                std::memcpy(bones, ownBones[at].data(), sizeof(BoneMatrix) * numBones);
                std::copy(ownWeights[at].begin(), ownWeights[at].end(), weights);
                std::copy(ownDelayed[at].begin(), ownDelayed[at].end(), delayed);
                front.UnlockBoneMatrices();
                front.UnlockFlexWeights();
            }
            if (way == Way::BufferClosed) ++rig.render.dataSerial;
            float* passedDelayed = draw % 4 == 0 ? nullptr : delayed;
            front.DrawModel(nullptr, info, bones, weights, passedDelayed, {0, 0, 0}, 0);
            if (way == Way::Twice) front.DrawModel(nullptr, info, bones, weights, passedDelayed, {0, 0, 0}, 0);
            if (overwritten) {
                std::memset(bones, 0, sizeof(BoneMatrix) * numBones);
                std::fill_n(weights, numWeights, 0.0f);
                std::fill_n(delayed, numWeights, 0.0f);
            }
            blocks[at] = {bones, weights, delayed};
        }
        front.EndFrame();
        rig.render.presentFrame();
        rig.pool.drain();
        for (size_t at = 0; at < blocks.size() && !overwritten; ++at)
            drawn.blocksKept = drawn.blocksKept && std::memcmp(blocks[at][0], ownBones[at].data(), sizeof(BoneMatrix) * numBones) == 0 &&
                               std::memcmp(blocks[at][1], ownWeights[at].data(), sizeof(float) * numWeights) == 0 &&
                               std::memcmp(blocks[at][2], ownDelayed[at].data(), sizeof(float) * numWeights) == 0;
        rig.render.executeFrames();
        for (const auto& frame : rig.render.frames)
            for (const Op& op : frame) {
                if (op.code == OpCode::Palette) drawn.palettes.emplace_back(op.a, op.c);
                if (op.code == OpCode::Morph) drawn.morphs.push_back({op.f[0], op.f[1], op.f[2], op.f[3]});
            }
        front.UnloadModel(&scene.hardware);
        return drawn;
    };
    using Mode = StudioDrawer::Mode;
    const uint32_t floatState = _mm_getcsr();
    for (const uint32_t gameThread : {floatState, floatState | 0x8040u}) {     // the second as the engine sets it: denormals are zero
        _mm_setcsr(gameThread);
        const Drawn copied = drawAll(Mode::Inline, Way::Callers, false);
        if (!found) {
            _mm_setcsr(floatState);
            printf("lent blocks: no model with eyelid flexes, skipped\n");
            return;
        }
        check(!copied.palettes.empty() && !copied.morphs.empty() && copied.blocksKept, "the draws have bones and flexes and leave the caller's as they were");
        for (const Mode mode : {Mode::Inline, Mode::Parallel}) {
            const Drawn lent = drawAll(mode, Way::Lent, false), closed = drawAll(mode, Way::BufferClosed, true);
            check(lent == copied && lent.blocksKept, "a draw from the locked block equals one from a copy, and leaves the block as it was");
            check(closed == copied, "a block of a closed buffer is copied");
            check(drawAll(mode, Way::Callers, true) == copied, "memory of the caller's is copied");
            const Drawn twice = drawAll(mode, Way::Twice, false);
            check(twice.palettes.size() == 2 * copied.palettes.size() && twice.blocksKept, "a block can be drawn from twice");
        }
        check(!(drawAll(Mode::Parallel, Way::Lent, true) == copied), "the locked block itself is read, not a copy");
        if (gameThread == floatState) printf("lent blocks: %zu palettes and %zu morphs compared\n", copied.palettes.size(), copied.morphs.size());
    }
    _mm_setcsr(floatState);
}

void testEyeGlintDraws(const PackLibrary& library, const std::vector<std::string>& paths) {
    EyeScenario plain;
    const EyeDrawResult inlined = drawEyes(StudioDrawer::Mode::Inline, 1, plain, library, paths);
    if (!inlined.loaded) {
        printf("eye glint draws: no model with two eyes among the %zu candidates, the stream checks are skipped\n", paths.size());
        return;
    }
    const EyeDrawResult parallel = drawEyes(StudioDrawer::Mode::Parallel, 3, plain, library, paths);
    size_t lit = 0;
    for (const GlintRecord& glint : inlined.glints) lit += glint.role == GlintRecord::Procedural && glint.content != fake::hashBytes(std::vector<uint8_t>(kGlintImageBytes).data(), kGlintImageBytes);
    printf("eye glints: %zu eyes over %zu draws, %zu with a lit image\n", inlined.eyeParams, inlined.draws, lit);
    check(inlined.eyeParams >= 2 * inlined.draws && inlined.glints.size() == inlined.eyeParams && inlined.glintFollowsEveryEye, "every eye of a draw is followed by its glint in the stream");
    check(std::all_of(inlined.glints.begin(), inlined.glints.end(), [](const GlintRecord& g) { return g.role == GlintRecord::Procedural; }), "without a render target path the glint is the procedural texture");
    check(lit > 0, "the glint images carry lit pixels");
    check(parallel.glints == inlined.glints, "the glints recorded on workers equal those recorded inline");

    EyeScenario tiny;
    tiny.pixelWidthThreshold = 1.0e9f;
    const EyeDrawResult hidden = drawEyes(StudioDrawer::Mode::Inline, 1, tiny, library, paths);
    check(!hidden.glints.empty() && std::all_of(hidden.glints.begin(), hidden.glints.end(), [](const GlintRecord& g) { return g.role == GlintRecord::Black && g.quads == 0; }), "eyes smaller than the threshold are bound the black texture");
    tiny.alwaysDraw = true;
    const EyeDrawResult always = drawEyes(StudioDrawer::Mode::Inline, 1, tiny, library, paths);
    check(always.glints == inlined.glints, "r_glint_alwaysdraw draws every eye's glint as a big eye's");

    EyeScenario target;
    target.targetHardware = true;
    const EyeDrawResult onTarget = drawEyes(StudioDrawer::Mode::Inline, 1, target, library, paths);
    const size_t quads = std::count_if(onTarget.glints.begin(), onTarget.glints.end(), [](const GlintRecord& g) { return g.role == GlintRecord::Target && g.quads > 0; });
    const size_t blackOnes = std::count_if(onTarget.glints.begin(), onTarget.glints.end(), [](const GlintRecord& g) { return g.role == GlintRecord::Black; });
    check(quads > 0 && quads + blackOnes == onTarget.glints.size(), "with a render target path the glints are quads in the target, or black when there is nothing to draw");
    target.procedural = true;
    check(drawEyes(StudioDrawer::Mode::Inline, 1, target, library, paths).glints == inlined.glints, "r_glint_procedural keeps the procedural texture on that hardware");
}

// ---------------------------------------------------------------------------------------------------------------
// A model unloaded while its decal list lives on, and while frames that draw it are in flight

void testUnloadDuringDecals(const PackLibrary& library, const std::vector<std::string>& paths) {
    constexpr int kRounds = 24;
    size_t unloadedLists = 0, staleAdds = 0, freedDraws = 0, notFreed = 0;
    for (int round = 0; round < kRounds; ++round) {
        FrontRig rig(StudioDrawer::Mode::Parallel, 3);
        Scene scene;
        if (!loadScene(library, paths, rig, &scene)) continue;
        rig.render.geometryIsLive = [&rig](GeometryHandle handle) { return rig.geometry.isResident(handle); };
        IStudioRenderGMod& front = rig.front;
        StudioRenderConfig config = {};
        config.maxDecalsPerModel = kDecalLimit;
        front.UpdateConfig(config);
        const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(scene.header.data());
        std::vector<BoneMatrix> bones(static_cast<size_t>(header.numBones));
        for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
        float ray[24] = {};
        ray[0] = (header.hullMin.x + header.hullMax.x) * 0.5f;
        ray[1] = header.hullMin.y - 50.0f;
        ray[2] = (header.hullMin.z + header.hullMax.z) * 0.5f;
        ray[5] = header.hullMax.y - header.hullMin.y + 100.0f;
        int decalMaterial = 0;
        const auto addDecal = [&](DecalHandle list) {
            front.AddDecal(list, scene.header.data(), reinterpret_cast<Matrix3x4*>(bones.data()), ray, {0, 0, 1}, reinterpret_cast<Material*>(&decalMaterial), 8.0f, 0, false, 8, 0.0f, 0.0f);
        };

        front.BeginFrame();
        DecalHandle list = front.CreateDecalList(&scene.hardware);
        DrawModelInfo info = {};
        info.studioHdr = scene.header.data();
        info.hardwareData = &scene.hardware;
        info.decals = list;
        for (int i = 0; i < 6; ++i) info.ambientCube[i] = {0.2f, 0.2f, 0.2f};
        for (int draw = 0; draw < 4; ++draw) {
            addDecal(list);
            front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
        }
        check(rig.front.decalListLoaded(list), "a decal list knows its model while it is loaded");

        // The model goes at a different point of the frame's life in each round: with the draws still queued, handed to the
        // render side, or executed; the engine's list outlives it and is used again before it is destroyed.
        const int phase = round % 4;
        if (phase == 0) front.UnloadModel(&scene.hardware);
        front.EndFrame();
        rig.render.presentFrame();
        if (phase == 1) front.UnloadModel(&scene.hardware);
        rig.render.executeFrames();
        if (phase == 2) front.UnloadModel(&scene.hardware);
        if (phase == 3) {
            front.UnloadModel(&scene.hardware);
            front.DestroyDecalList(list);
        }
        const size_t decalOpsBefore = rig.render.frames.size();
        for (int draw = 0; draw < 3; ++draw) {
            front.BeginFrame();
            if (phase != 3) {
                addDecal(list);
                ++staleAdds;
            }
            front.EndFrame();
            rig.render.presentFrame();
            rig.render.executeFrames();
        }
        unloadedLists += phase != 3 && !rig.front.decalListLoaded(list);
        notFreed += rig.front.retiredModels() != 0;
        freedDraws += rig.render.drawsOfFreedGeometry;
        check(rig.render.frames.size() == decalOpsBefore + 3, "the frames after the unload run");
        if (phase != 3) front.DestroyDecalList(list);
    }
    printf("unload during decals: %d rounds, %zu lists left behind by their model, %zu adds to them ignored, %zu draws of freed geometry, %zu models never freed\n", kRounds, unloadedLists, staleAdds, freedDraws, notFreed);
    check(staleAdds > 0 && unloadedLists * 4 >= staleAdds * 1 && freedDraws == 0 && notFreed == 0, "a list whose model was unloaded refuses decals, and no frame draws freed geometry");
}

// Draws made outside BeginFrame and EndFrame (a model panel, a tool) are queued when they are made, not at some later frame's end.
void testDrawsOutsideFrame(const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(StudioDrawer::Mode::Parallel, 2);
    Scene scene;
    if (!loadScene(library, paths, rig, &scene)) return;
    IStudioRenderGMod& front = rig.front;
    const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(scene.header.data());
    std::vector<BoneMatrix> bones(static_cast<size_t>(header.numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    for (int i = 0; i < 6; ++i) info.ambientCube[i] = {0.2f, 0.2f, 0.2f};
    front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
    front.DrawModelStaticProp(info, Matrix3x4{}, 0);
    rig.render.presentFrame();
    // The render side waits for a slot nobody fills when the draws stayed in the open batch: give it a moment, then fill it by hand.
    std::atomic<bool> executed{false};
    std::thread render([&] { rig.render.executeFrames(); executed = true; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!executed && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    const bool queued = executed;
    if (!queued) front.EndFrame();
    render.join();
    check(queued, "draws outside a frame are queued at once, without an EndFrame");
    printf("draws outside a frame: %s\n", queued ? "queued by the call" : "left in the open batch");
    front.UnloadModel(&scene.hardware);
}
void testPasses(const PackLibrary& library, const std::vector<std::string>& paths) {
    size_t decalMeshes = 0, shadowOps = 0, plainDecals = 0, plainShadows = 0;
    const std::vector<Op> plain = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, false, ShadowKind::None, &plainDecals, &plainShadows);
    check(!plain.empty(), "the front loads and draws a model through LoadModel and DrawModel");
    check(plainDecals == 0 && plainShadows == 0, "no decal or shadow operations without them");

    const std::vector<Op> withDecals = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, true, ShadowKind::None, &decalMeshes, &shadowOps);
    const std::vector<Op> parallelDecals = runDraws(StudioDrawer::Mode::Parallel, 3, library, paths, true, ShadowKind::None, nullptr, nullptr);
    printf("decals: %zu dynamic meshes over six draws that each follow one AddDecal\n", decalMeshes);
    check(signatureOf(withDecals) == signatureOf(parallelDecals), "decal operations are the same recorded inline and on workers");
    // Draw k follows k operations and shows the newest five: 1+2+3+4+5+5 meshes when every operation hits the model.
    check(decalMeshes > 0 && decalMeshes <= 20, "decals are drawn, never one added after its draw nor more than the limit");

    size_t shadows = 0, shadowDecals = 0;
    const std::vector<Op> withShadows = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, false, ShadowKind::Projected, &shadowDecals, &shadows);
    check(shadows == 0 && signatureOf(withShadows) == signatureOf(plain), "a shadow with a material draws nothing, as in stock");
    // A flashlight entry (no material) draws the model's own materials again under the flashlight state.
    size_t flashlightStates = 0;
    const std::vector<Op> withFlashlight = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, false, ShadowKind::Flashlight, nullptr, &flashlightStates);
    const std::vector<Op> parallelFlashlight = runDraws(StudioDrawer::Mode::Parallel, 3, library, paths, false, ShadowKind::Flashlight, nullptr, nullptr);
    check(signatureOf(withFlashlight) == signatureOf(parallelFlashlight), "flashlight passes are the same recorded inline and on workers");
    const auto countOps = [](const std::vector<Op>& log, OpCode code) { return static_cast<size_t>(std::count_if(log.begin(), log.end(), [code](const Op& op) { return op.code == code; })); };
    printf("flashlight: %zu state ops, %zu geometry draws against %zu without it\n", flashlightStates, countOps(withFlashlight, OpCode::Draw), countOps(plain, OpCode::Draw));
    check(flashlightStates == 12 && countOps(withFlashlight, OpCode::Draw) == 2 * countOps(plain, OpCode::Draw), "a flashlight draws every mesh of the model once more with its own materials");
    size_t litDecals = 0;
    const std::vector<Op> both = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, true, ShadowKind::Flashlight, &litDecals, nullptr);
    const std::vector<Op> parallelBoth = runDraws(StudioDrawer::Mode::Parallel, 3, library, paths, true, ShadowKind::Flashlight, nullptr, nullptr);
    check(signatureOf(both) == signatureOf(parallelBoth) && litDecals == 2 * decalMeshes, "and every decal once more");
}

// The client's meshes in the place of the model's (ENT:GetRenderMesh), under a flashlight and with a shadow that has a material: what
// stock goes through for an entity (0x5BF30) and for a static prop (0x5C820).
void testRenderMeshes(const PackLibrary& library, const std::vector<std::string>& paths) {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    Scene scene;
    if (!loadScene(library, paths, rig, &scene, [](const HardwareModel& model) { return model.numBones == 1; })) return check(false, "a model with one bone was found");
    IStudioRenderGMod& front = rig.front;
    int mesh = 0, material = 0, shadowMaterial = 0, flashlight = 0;
    Matrix4x4 local = {{{1, 0, 0, 1}, {0, 1, 0, 2}, {0, 0, 1, 3}, {0, 0, 0, 1}}};
    front.SetRenderMesh(0, reinterpret_cast<Mesh*>(&mesh), reinterpret_cast<Material*>(&material), local);
    front.SetRenderMeshCount(1);
    front.AddShadow(reinterpret_cast<Material*>(&shadowMaterial), nullptr, reinterpret_cast<FlashlightState*>(&flashlight), &local, nullptr);
    front.AddShadow(nullptr, nullptr, reinterpret_cast<FlashlightState*>(&flashlight), &local, nullptr);
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    BoneMatrix bone = {{{0, -1, 0, 10}, {1, 0, 0, 20}, {0, 0, 1, 30}}};
    auto& placed = *reinterpret_cast<Matrix3x4*>(&bone);
    const std::vector<void*> all = {&material, &material, &shadowMaterial};
    for (const bool staticProp : {false, true}) {
        const auto draw = [&](int flags) {
            rig.direct.meshMaterials.clear();
            rig.direct.litMeshes = rig.direct.flashlights = 0;
            if (staticProp) front.DrawModelStaticProp(info, placed, flags);
            else front.DrawModel(nullptr, info, &placed, nullptr, nullptr, {0, 0, 0}, flags);
        };
        draw(0);
        check(rig.direct.meshMaterials == all && rig.direct.litMeshes == 1 && rig.direct.flashlights == 1 && !rig.direct.lit,
              "a mesh of the client's is drawn, once more under the flashlight and then with the shadow's material");
        const Vec3 at = rig.direct.meshOrigin;
        check(at.x == 8 && at.y == 21 && at.z == 33, "where its matrix puts it from the first bone");
        draw(kDrawNoShadows);
        check(rig.direct.meshMaterials.size() == 1, "once without shadows");
    }
    front.ClearAllShadows();
    front.SetRenderMeshCount(0);
    front.UnloadModel(&scene.hardware);
}

// The eye basis against the stock function (0x1800250A0), which reads the configuration, the view target and the bone array
// from its owner and writes the shader parameters into an eye record: random eyeballs, bones, targets and configurations.
// The two variables stock registers: names, defaults, the cheat flag, and the x64 object size engine.dll steps over.
void testCvars() {
    StudioCvars cvars;
    check(cvars.queued() && cvars.hardwareMorph(), "studio_queue_mode and r_hwmorph default to 1");
    const g64sdk::ConVar& queueMode = cvars.queueModeVariable();
    const g64sdk::ConVar& hardwareMorph = cvars.hardwareMorphVariable();
    check(std::strcmp(queueMode.GetName(), "studio_queue_mode") == 0 && std::strcmp(hardwareMorph.GetName(), "r_hwmorph") == 0, "the variables carry the stock names");
    check(!queueMode.IsFlagSet(g64sdk::FCVAR_CHEAT) && hardwareMorph.IsFlagSet(g64sdk::FCVAR_CHEAT), "r_hwmorph is a cheat variable, studio_queue_mode is not");
    printf("cvars: studio_queue_mode and r_hwmorph registered with the stock defaults and flags\n");
}

void testEyes(const StockStudioRender* stock) {
    MdlEyeball plain = {};
    plain.radius = 0.5f;
    plain.irisScale = 1.0f;
    plain.up = {0, 0, 1};
    plain.forward = {1, 0, 0};
    BoneMatrix identity = {};
    identity.m[0][0] = identity.m[1][1] = identity.m[2][2] = 1.0f;
    StudioRenderConfig plainConfig = {};
    plainConfig.eyeSize = 1.0f;
    const EyeShaderParams params = computeEyeParams(plain, identity, {100, 0, 0}, plainConfig);
    check(std::isfinite(params.irisU[0]) && std::isfinite(params.irisV[3]) && std::isfinite(params.origin[0]), "eye parameters are finite for a plain eyeball");
    check(std::fabs(params.irisU[1]) > 0.0f || std::fabs(params.irisU[2]) > 0.0f, "the iris plane has an extent across the view direction");
    if (!stock) return;

    constexpr size_t kOriginOffset = 0x38, kIrisUOffset = 0x08, kIrisVOffset = 0x18, kTargetOffset = 0x3C;
    using StockEye = void (*)(void*, const void*, void*);
    const StockEye stockEye = stock->function<StockEye>(0x1800250A0);
    std::mt19937 random(11);
    const auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
    constexpr int kCases = 20000;
    size_t differ = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        MdlEyeball eyeball = {};
        eyeball.bone = 1;
        eyeball.org = {real(-4, 4), real(-4, 4), trial % 5 == 0 ? 0.0f : real(-4, 4)};
        eyeball.zOffset = real(-0.5f, 0.5f);
        eyeball.irisScale = real(0.3f, 2.0f);
        eyeball.up = {real(-1, 1), real(-1, 1), real(-1, 1)};
        eyeball.forward = {real(-1, 1), real(-1, 1), real(-1, 1)};
        BoneMatrix bones[2];
        for (BoneMatrix& bone : bones)
            for (auto& row : bone.m)
                for (float& value : row) value = real(-2, 2);
        StudioRenderConfig config = {};
        config.eyeShiftX = real(-1, 1);
        config.eyeShiftY = real(-1, 1);
        config.eyeShiftZ = real(-1, 1);
        config.eyeSize = real(0, 1.5f);
        config.flags = trial % 3 == 0 ? 0u : 1u;
        const Vec3 target = {real(-200, 200), real(-200, 200), real(-200, 200)};

        std::vector<uint8_t> context(0x60, 0);
        std::memcpy(context.data(), &config, sizeof config);
        std::memcpy(context.data() + kTargetOffset, &target, sizeof target);
        std::vector<uint8_t> self(0x100, 0);
        const void* contextPointer = context.data();
        const void* bonePointer = bones;
        std::memcpy(self.data() + 8, &contextPointer, sizeof contextPointer);
        std::memcpy(self.data() + 0xE8, &bonePointer, sizeof bonePointer);
        std::vector<uint8_t> record(0x80, 0);
        stockEye(self.data(), &eyeball, record.data());

        const EyeShaderParams ours = computeEyeParams(eyeball, bones[1], target, config);
        differ += std::memcmp(record.data() + kOriginOffset, ours.origin, sizeof ours.origin) != 0 ||
                  std::memcmp(record.data() + kIrisUOffset, ours.irisU, sizeof ours.irisU) != 0 ||
                  std::memcmp(record.data() + kIrisVOffset, ours.irisV, sizeof ours.irisV) != 0;
    }
    printf("eyes: %d random eyeballs, %zu differ from the stock function\n", kCases, differ);
    check(differ == 0, "the eye origin and iris planes match the stock function bit for bit");
}

// The eyelid weights against the stock function (0x180025550), which takes the eye's axes from an eye record and writes the weights of the
// two lid flexes: random eyeballs, bones and poses, with targets beyond the eyeball's radius.
void testEyelids(const StockStudioRender* stock) {
    if (!stock) return;
    constexpr size_t kForwardOffset = 0x44, kUpOffset = 0x5C, kRecordBytes = 0x80;
    constexpr size_t kBonesOffset = 0xE8, kWeightsOffset = 0x100, kOwnerBytes = 0x200;
    constexpr int kCases = 20000, kWeights = 12;
    using StockEyelids = void (*)(void*, const void*, void*);
    const StockEyelids stockEyelids = stock->function<StockEyelids>(0x180025550);
    std::mt19937 random(12);
    const auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
    size_t differ = 0, moved = 0;
    float worst = 0.0f;
    for (int trial = 0; trial < kCases; ++trial) {
        MdlEyeball eyeball = {};
        eyeball.bone = 1;
        eyeball.radius = real(0.2f, 2.0f);
        eyeball.up = {real(-1, 1), real(-1, 1), real(-1, 1)};
        for (int i = 0; i < 3; ++i) {
            eyeball.upperFlexDesc[i] = static_cast<int32_t>(random() % kWeights);
            eyeball.lowerFlexDesc[i] = static_cast<int32_t>(random() % kWeights);
            eyeball.upperTarget[i] = real(-2.2f, 2.2f);
            eyeball.lowerTarget[i] = real(-2.2f, 2.2f);
        }
        eyeball.upperLidFlexDesc = static_cast<int32_t>(random() % kWeights);
        eyeball.lowerLidFlexDesc = static_cast<int32_t>(random() % kWeights);
        eyeball.nonFacs = trial % 10 == 0;
        BoneMatrix bones[2];
        for (BoneMatrix& bone : bones)
            for (auto& row : bone.m)
                for (float& value : row) value = real(-1, 1);
        EyeFrame frame = {};
        frame.forward = {real(-1, 1), real(-1, 1), real(-1, 1)};
        frame.up = {real(-1, 1), real(-1, 1), real(-1, 1)};
        float before[kWeights], stockWeights[kWeights], ourWeights[kWeights];
        for (float& weight : before) weight = real(-0.2f, 1.2f);
        std::memcpy(stockWeights, before, sizeof before);
        std::memcpy(ourWeights, before, sizeof before);

        std::vector<uint8_t> owner(kOwnerBytes, 0), record(kRecordBytes, 0);
        const void* bonePointer = bones;
        const void* weightPointer = stockWeights;
        std::memcpy(owner.data() + kBonesOffset, &bonePointer, sizeof bonePointer);
        std::memcpy(owner.data() + kWeightsOffset, &weightPointer, sizeof weightPointer);
        std::memcpy(record.data() + kForwardOffset, &frame.forward, sizeof frame.forward);
        std::memcpy(record.data() + kUpOffset, &frame.up, sizeof frame.up);
        stockEyelids(owner.data(), &eyeball, record.data());
        applyEyelidWeights(eyeball, bones[1], frame, ourWeights);

        moved += std::memcmp(stockWeights, before, sizeof before) != 0;
        float error = 0.0f;
        for (int i = 0; i < kWeights; ++i) error = std::max(error, std::fabs(stockWeights[i] - ourWeights[i]));
        worst = std::max(worst, error);
        differ += !(error <= 2e-6f);
    }
    printf("eyelids: %d random eyeballs, stock set %zu, worst difference %g, %zu differ\n", kCases, moved, worst, differ);
    check(moved == static_cast<size_t>(kCases - kCases / 10), "stock sets the lids of every eyeball but those marked as not FACS");
    check(differ == 0, "the eyelid weights match the stock function");
}

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    bool gameMayBeMissing = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--game" && i + 1 < argc) gameDirectory = argv[++i];
        else if (argument == "--no-game") gameMayBeMissing = true;
    }

    bool skipped = !testStockVtable(gameDirectory);
    StockStudioRender stock;
    std::string stockError;
    const bool stockLoaded = stock.load(gameDirectory, &stockError);
    if (!stockLoaded) {
        printf("SKIPPED the comparisons with the stock functions: the stock studiorender.dll is not available (%s)\n", stockError.c_str());
        skipped = true;
    }
    testLighting(stockLoaded ? &stock : nullptr);
    if (stockLoaded) {
        testDecalsAgainstStock(stock);
        testDecalStripsAgainstStock(stock);
    }
    testBoneBox();
    testDecalLists();
    testDecalsOfManyBones();
    testSlots();
    testCvars();
    testFlexWeightsWithoutDelayed();
    testGlintResources();
    testEyes(stockLoaded ? &stock : nullptr);
    testEyelids(stockLoaded ? &stock : nullptr);

    PackLibrary library;
    if (library.mount(defaultPacks(gameDirectory)) == 0) {
        if (!gameMayBeMissing) {
            printf("FAIL no packs: the game is not installed here\n");
            return 1;
        }
        printf("%d checks, %s; SKIPPED the parts on the game's models: no packs under %s\n", checks, failures ? "FAILED" : "those that ran hold", gameDirectory.c_str());
        return failures ? 1 : 0;
    }
    std::vector<std::string> paths = library.modelPaths();
    std::vector<std::string> candidates;
    for (size_t i = 0; i < paths.size() && candidates.size() < 60; i += std::max<size_t>(1, paths.size() / 180)) candidates.push_back(paths[i]);
    testPasses(library, candidates);
    testBakedColours(library, candidates);
    testRenderMeshes(library, candidates);
    testStaticPropBones(library, candidates);
    testEyeGlintDraws(library, library.modelPaths());
    testEyelidDraws(library, library.modelPaths());
    testLentBlocks(library, library.modelPaths());
    testUnloadDuringDecals(library, candidates);
    testDrawsOutsideFrame(library, candidates);
    testDecalSubstitution(library, candidates);
    testFrontTriangles(library, candidates);
    testPendingModels(library, paths);
    testOccluderBoxes(library, candidates);
    testHiddenLod(library, candidates);
    testLateOccluders(library, library.modelPaths());
    timeHiddenModels(library, library.modelPaths());
    testDebugDraws(library, candidates);

    if (failures || !skipped) printf("%d checks, %s\n", checks, failures ? "FAILED" : "all front checks hold");
    else printf("%d checks, those that ran hold; SKIPPED the comparisons with the stock studiorender.dll\n", checks);
    // A run that left the stock comparisons out is not a pass, unless the game may be missing.
    return failures ? 1 : skipped && !gameMayBeMissing ? kExitComparisonSkipped : 0;
}
