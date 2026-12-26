// GetTriangles (triangles.h) against the stock function (0x180027200) on real models: the stock DLL is loaded, given the structures
// the engine would (a hardware data tree built from the .vtx, a vertex cache that returns the model's flattened .vvd, a copy of the
// .mdl) and called; the replacement runs on the same inputs and every field stock writes must agree, the layout of the caller's vectors
// (size, allocation count) included.
#include "corpus.h"
#include "stock_dll.h"
#include "triangles.h"
#include "vertex_source.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>

using namespace sr;

constexpr int kStockLastLod = -2;

namespace {

int failures = 0;

void fail(const std::string& path, const char* what) {
    ++failures;
    if (failures <= 20) printf("  FAIL %s: %s\n", path.c_str(), what);
}

// The vertex cache stock asks for the model's vertex file (IMDLCache slot 6). The cache hands out the file with its fixups applied.
const void* cachedVertexFile = nullptr;
const void* __fastcall getVertexData(void*, void*) { return cachedVertexFile; }

struct FakeVertexCache {
    const void* (__fastcall* slots[16])(void*, void*);
    FakeVertexCache() {
        for (auto& slot : slots) slot = &getVertexData;
    }
};

// The .vvd as the cache holds it: the fixups applied, so the vertices and tangents are in the order of the root LOD.
std::vector<uint8_t> flattenedVvd(const VvdView& vvd) {
    VertexSource source;
    std::string error;
    source.open(vvd, &error);
    const VvdHeader& header = vvd.header();
    const int64_t count = header.numFixups ? [&] { int64_t total = 0; for (int i = 0; i < header.numFixups; ++i) total += vvd.fixup(i)->numVertexes; return total; }() : header.numLodVertexes[0];
    std::vector<uint8_t> flat(sizeof(VvdHeader) + static_cast<size_t>(count) * (sizeof(VvdVertex) + sizeof(Vec4)));
    VvdHeader out = header;
    out.numFixups = 0;
    out.fixupTableStart = 0;
    out.vertexDataStart = sizeof(VvdHeader);
    out.tangentDataStart = out.vertexDataStart + static_cast<int32_t>(count * sizeof(VvdVertex));
    std::memcpy(flat.data(), &out, sizeof out);
    for (int64_t i = 0; i < count; ++i) {
        const int64_t raw = source.rawIndex(i);
        const VvdVertex& vertex = source.vertex(raw);
        const Vec4 tangent = source.tangent(raw);
        std::memcpy(flat.data() + out.vertexDataStart + i * sizeof(VvdVertex), &vertex, sizeof vertex);
        std::memcpy(flat.data() + out.tangentDataStart + i * sizeof(Vec4), &tangent, sizeof tangent);
    }
    return flat;
}

// The hardware data tree stock walks, over the .vtx's own strips.
struct StockHardware {
    StudioHardwareData data{};
    std::vector<StudioLodData> lods;
    std::vector<std::vector<StudioMeshData>> meshes;
    std::vector<std::vector<StudioMeshGroup>> groups;                 // flat, referenced by the mesh entries
    std::vector<std::vector<uint16_t>> vertexMaps, indexCopies;
    std::vector<void*> materials;
};

bool buildStockHardware(const MdlView& mdl, const VtxView& vtx, StockHardware* hw) {
    const int numLods = vtx.header().numLods;
    hw->lods.resize(static_cast<size_t>(numLods));
    hw->meshes.resize(static_cast<size_t>(numLods));
    hw->groups.resize(static_cast<size_t>(numLods));
    hw->vertexMaps.reserve(100000);
    hw->indexCopies.reserve(100000);
    for (int i = 0; i < mdl.header().numTextures; ++i) hw->materials.push_back(reinterpret_cast<void*>(uintptr_t{0x1000} + static_cast<uintptr_t>(i) * 16));
    int numMeshes = 0;
    for (int lod = 0; lod < numLods; ++lod) {
        std::vector<StudioMeshData>& meshes = hw->meshes[static_cast<size_t>(lod)];
        std::vector<std::vector<StudioMeshGroup>> perMesh;
        for (int b = 0; b < mdl.header().numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = mdl.bodyPart(b);
            const VtxBodyPart* vtxBodyPart = vtx.bodyPart(b);
            for (int m = 0; bodyPart && vtxBodyPart && m < bodyPart->numModels; ++m) {
                const MdlModel* model = mdl.model(*bodyPart, m);
                const VtxModel* vtxModel = vtx.model(*vtxBodyPart, m);
                const VtxModelLod* vtxLod = vtxModel ? vtx.lod(*vtxModel, lod) : nullptr;
                if (!model || !vtxLod) return false;
                for (int k = 0; k < model->numMeshes; ++k) {
                    const VtxMesh* vtxMesh = vtx.mesh(*vtxLod, k);
                    if (!vtxMesh) return false;
                    std::vector<StudioMeshGroup> built;
                    for (int g = 0; g < vtxMesh->numStripGroups; ++g) {
                        const VtxStripGroup* group = vtx.stripGroup(*vtxMesh, g);
                        const VtxVertex* vertices = vtx.vertices(*group);
                        const VtxIndex* indices = vtx.indices(*group);
                        std::vector<uint16_t> map, copy;
                        for (int v = 0; v < group->numVerts; ++v) map.push_back(vertices[v].origMeshVertId);
                        for (int i = 0; i < group->numIndices; ++i) copy.push_back(indices[i].value);
                        hw->vertexMaps.push_back(std::move(map));
                        hw->indexCopies.push_back(std::move(copy));
                        StudioMeshGroup stock = {};
                        stock.numStrips = group->numStrips;
                        stock.stripData = group->numStrips ? const_cast<VtxStrip*>(vtx.strip(*group, 0)) : nullptr;
                        stock.groupIndexToMeshIndex = hw->vertexMaps.back().data();
                        stock.indices = hw->indexCopies.back().data();
                        stock.numVertices = group->numVerts;
                        built.push_back(stock);
                    }
                    perMesh.push_back(std::move(built));
                }
            }
        }
        numMeshes = static_cast<int>(perMesh.size());
        hw->groups[static_cast<size_t>(lod)].reserve(1);
        // Every mesh's groups live in one array; the mesh entries point into it.
        std::vector<StudioMeshGroup>& flat = hw->groups[static_cast<size_t>(lod)];
        std::vector<size_t> first;
        for (const auto& built : perMesh) {
            first.push_back(flat.size());
            flat.insert(flat.end(), built.begin(), built.end());
        }
        meshes.resize(perMesh.size());
        for (size_t i = 0; i < perMesh.size(); ++i) {
            meshes[i].numGroups = static_cast<int32_t>(perMesh[i].size());
            meshes[i].groups = perMesh[i].empty() ? nullptr : flat.data() + first[i];
        }
        StudioLodData& stockLod = hw->lods[static_cast<size_t>(lod)];
        stockLod = {};
        stockLod.meshData = meshes.data();
        stockLod.numMaterials = static_cast<int32_t>(hw->materials.size());
        stockLod.materials = hw->materials.data();
    }
    hw->data.rootLod = std::min<int>(mdl.header().rootLod, numLods - 1);
    hw->data.numLods = numLods;
    hw->data.lods = hw->lods.data();
    hw->data.numStudioMeshes = numMeshes;
    return true;
}

bool sameVector(const UtlVectorLayout& a, const UtlVectorLayout& b) { return a.size == b.size && a.allocationCount == b.allocationCount && a.growSize == b.growSize && (a.memory == nullptr) == (b.memory == nullptr) && a.elements == a.memory && b.elements == b.memory; }

// The fields of a vertex stock writes: it leaves the tangent alone when the model has none and the weights past the vertex's bones.
bool sameVertex(const TrianglesVertex& stock, const TrianglesVertex& ours, bool tangents) {
    if (std::memcmp(&stock, &ours, offsetof(TrianglesVertex, tangent)) != 0) return false;
    if (tangents && std::memcmp(stock.tangent, ours.tangent, sizeof stock.tangent) != 0) return false;
    if (std::memcmp(stock.texCoord, ours.texCoord, sizeof stock.texCoord) != 0 || stock.numBones != ours.numBones) return false;
    for (int k = 0; k < std::min(stock.numBones, 3); ++k)
        if (std::memcmp(&stock.boneWeight[k], &ours.boneWeight[k], 4) != 0 || stock.boneIndex[k] != ours.boneIndex[k]) return false;
    return true;
}

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    size_t wanted = 400;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--game" && i + 1 < argc) gameDirectory = argv[++i];
        else if (std::string(argv[i]) == "--models" && i + 1 < argc) wanted = static_cast<size_t>(atoi(argv[++i]));
    }
    StockStudioRender stock;
    std::string error;
    if (!stock.load(gameDirectory, &error)) {
        printf("stock: not available (%s), GetTriangles is not compared\n", error.c_str());
        return 0;
    }
    PackLibrary library;
    if (library.mount(defaultPacks(gameDirectory)) == 0) {
        printf("FAIL no packs: the game is not installed here\n");
        return 1;
    }
    EngineAllocator memory;
    if (!memory.attach()) {
        printf("FAIL tier0.dll is not loaded\n");
        return 1;
    }

    using StockGetTriangles = void (*)(void*, const DrawModelInfo*, const BoneMatrix*, GetTrianglesOutput*);
    const StockGetTriangles stockGetTriangles = stock.function<StockGetTriangles>(0x180027200);
    // stock's global IMDLCache* (0x1807EDEC0)
    void** cacheVariable = reinterpret_cast<void**>(stock.function<uint8_t*>(0x1807EDEC0));
    FakeVertexCache cache;
    void* cacheVtable = cache.slots;
    void* cacheObject = &cacheVtable;
    void* savedCache = *cacheVariable;
    *cacheVariable = cacheObject;

    const std::vector<std::string> paths = library.modelPaths();
    std::mt19937 random(31);
    size_t compared = 0, batchesCompared = 0, trianglesCompared = 0, verticesCompared = 0, skipped = 0;
    const size_t step = std::max<size_t>(1, paths.size() / (wanted * 2));
    for (size_t index = 0; index < paths.size() && compared < wanted; index += step) {
        ModelFiles files;
        if (!library.loadModel(paths[index], files) || files.vtx.empty() || files.vvd.empty() || files.mdl.size() < sizeof(MdlHeader)) continue;
        MdlView mdl;
        VvdView vvd;
        VtxView vtx;
        ModelData data;
        if (!mdl.open(files.mdl.data(), files.mdl.size(), &error) || !vvd.open(files.vvd.data(), files.vvd.size(), &error) ||
            !vtx.open(files.vtx.data(), files.vtx.size(), mdl, &error) || !prepareModel(mdl, vvd, vtx, BuildOptions(), &data, &error) || mdl.header().numBones > kMaxStudioBones) {
            ++skipped;
            continue;
        }
        TriangleGeometry geometry;
        if (!buildTriangleGeometry(mdl, vvd, vtx, &geometry, &error)) {
            fail(paths[index], error.c_str());
            continue;
        }
        HardwareModel model(nullptr);
        model.body = data.body;
        model.numBones = data.numBones;
        model.bonePoses = data.bonePoses;
        StockHardware hardware;
        if (!buildStockHardware(mdl, vtx, &hardware)) {
            ++skipped;
            continue;
        }
        model.materials = hardware.materials;
        const std::vector<uint8_t> flatVvd = flattenedVvd(vvd);
        cachedVertexFile = flatVvd.data();
        std::vector<uint8_t> headerCopy = files.mdl;       // stock stores the vertex pointers into the header
        MdlView stockMdl;
        stockMdl.open(headerCopy.data(), headerCopy.size(), &error);

        for (int trial = 0; trial < 3; ++trial) {
            DrawModelInfo info = {};
            info.studioHdr = headerCopy.data();
            info.hardwareData = &hardware.data;
            info.lod = trial == 0 ? 0 : (trial == 1 ? kStockLastLod : static_cast<int>(random() % 4));
            info.body = static_cast<int>(random() % 7);
            info.skin = static_cast<int>(random() % 3);
            std::vector<BoneMatrix> bones(static_cast<size_t>(std::max(mdl.header().numBones, 1)));
            for (BoneMatrix& bone : bones)
                for (auto& row : bone.m)
                    for (float& value : row) value = static_cast<float>(static_cast<int>(random() % 2001) - 1000) / 500.0f;

            auto stockOut = std::make_unique<GetTrianglesOutput>();
            auto ourOut = std::make_unique<GetTrianglesOutput>();
            std::memset(stockOut.get(), 0, sizeof(GetTrianglesOutput));
            std::memset(ourOut.get(), 0, sizeof(GetTrianglesOutput));
            std::vector<uint8_t> self(0x200, 0);
            stockGetTriangles(self.data(), &info, bones.data(), stockOut.get());
            const TrianglesQuery query = {hardware.data.rootLod, hardware.data.numLods, info.lod, info.body, info.skin};
            getTriangles(model, geometry, query, bones.data(), memory, ourOut.get());

            ++compared;
            if (!sameVector(stockOut->batches, ourOut->batches)) {
                fail(paths[index], "the batch vector differs");
            } else {
                const TrianglesBatch* stockBatches = static_cast<const TrianglesBatch*>(stockOut->batches.memory);
                const TrianglesBatch* ourBatches = static_cast<const TrianglesBatch*>(ourOut->batches.memory);
                int64_t tangentCount = 0;
                const bool tangents = vvd.tangents(&tangentCount) != nullptr;
                for (int b = 0; b < stockOut->batches.size; ++b) {
                    ++batchesCompared;
                    const TrianglesBatch& s = stockBatches[b];
                    const TrianglesBatch& o = ourBatches[b];
                    if (s.material != o.material) fail(paths[index], "a batch's material differs");
                    if (!sameVector(s.vertices, o.vertices) || !sameVector(s.indices, o.indices)) {
                        fail(paths[index], "a batch's vector layout differs");
                        continue;
                    }
                    const TrianglesVertex* sv = static_cast<const TrianglesVertex*>(s.vertices.memory);
                    const TrianglesVertex* ov = static_cast<const TrianglesVertex*>(o.vertices.memory);
                    for (int v = 0; v < s.vertices.size; ++v, ++verticesCompared)
                        if (!sameVertex(sv[v], ov[v], tangents)) {
                            fail(paths[index], "a vertex differs");
                            break;
                        }
                    if (s.indices.size && std::memcmp(s.indices.memory, o.indices.memory, static_cast<size_t>(s.indices.size) * sizeof(int32_t)) != 0) fail(paths[index], "indices differ");
                    trianglesCompared += static_cast<size_t>(s.indices.size) / 3;
                }
                // The matrices of the bones the chosen LOD's vertices use.
                const int lod = trianglesLod(query);
                for (int bone = 0; bone < mdl.header().numBones; ++bone) {
                    int32_t flags;
                    std::memcpy(&flags, files.mdl.data() + mdl.header().boneIndex + bone * 216 + 0xA0, sizeof flags);
                    const bool used = (mdl.header().flags & 0x10) ? bone == 0 : (static_cast<uint32_t>(flags) & (0x400u << lod)) != 0;
                    if (used && std::memcmp(&stockOut->poseToWorld[bone], &ourOut->poseToWorld[bone], sizeof(BoneMatrix)) != 0) fail(paths[index], "a pose-to-world matrix differs");
                }
            }
            for (GetTrianglesOutput* out : {stockOut.get(), ourOut.get()}) {
                releaseTriangles(out, memory);
                if (out->batches.memory) memory.free(out->batches.memory);
            }
        }
    }
    *cacheVariable = savedCache;
    printf("GetTriangles: %zu calls on real models (%zu batches, %zu vertices, %zu triangles; %zu models skipped), %d failures against the stock function\n",
           compared, batchesCompared, verticesCompared, trianglesCompared, skipped, failures);
    return failures ? 1 : 0;
}
