// The vertex packing of vertex_format.cpp against the stock functions that fill a vertex of a model's mesh: the UBYTE4 normal and tangent
// codecs (0x18000C590, 0x18000C6E0) on random vectors, and R_AddVertexToMesh (0x18005E500) on the vertices of real models, called with a
// fabricated mesh builder whose fields are the ones that function reads and advances. Position, normal and tangent, colour, texture
// coordinate and the compressed bone weights must agree bit for bit, and the function must refuse the same vertices.
#include "corpus.h"
#include "stock_dll.h"
#include "vertex_format.h"
#include "vec_math.h"
#include "vertex_source.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>

using namespace sr;

namespace {

int failures = 0;
const char* stage = "";

void fail(const std::string& what, const char* detail) {
    ++failures;
    if (failures <= 20) printf("  FAIL %s: %s\n", what.c_str(), detail);
}

// The fields of the mesh builder the stock functions touch (offsets from the function bodies): `normal` is the dword the codecs write
// at [builder + 0x110]; the vertex function reads strides from the block at +0x158 and the output pointers inside it.
struct FakeBuilder {
    alignas(16) uint8_t bytes[0x300] = {};
    template <class T>
    T& at(size_t offset) { return *reinterpret_cast<T*>(bytes + offset); }
};

constexpr size_t kCodecNormalPointer = 0x110;
constexpr size_t kBlock = 0x158;
constexpr size_t kPositionStride = kBlock + 0x00, kWeightStride = kBlock + 0x04, kBoneIndexStride = kBlock + 0x08, kNormalStride = kBlock + 0x0C,
                 kColorStride = kBlock + 0x10, kTexCoordStride = kBlock + 0x18;
constexpr size_t kCurrentVertex = kBlock + 0x104, kPositionPointer = kBlock + 0x108, kNormalPointer = kBlock + 0x110, kTexCoordPointer = kBlock + 0x118,
                 kColorPointer = kBlock + 0x158;
constexpr size_t kBoneWeightCount = 0x1A8, kWeightBuffer = 0x1B8, kBoneIndexBuffer = 0x1C0;

using StockCodec = void (*)(void* builder, const float* vector);
using StockAddVertex = bool (*)(void*, void*, uint8_t, FakeBuilder*, const VtxVertex*, const MdlMesh*, const void* meshVertexData, bool skinned);

void testCodecs(const StockStudioRender& stock) {
    const StockCodec normalCodec = stock.function<StockCodec>(0x18000C590);
    const StockCodec tangentCodec = stock.function<StockCodec>(0x18000C6E0);
    std::mt19937 random(5);
    std::uniform_real_distribution<float> any(-1.0f, 1.0f);
    size_t cases = 0, differing = 0;
    for (int i = 0; i < 4000000; ++i) {
        Vec3 v = {any(random), any(random), any(random)};
        switch (i % 6) {
            case 1: v.x = 0.0f; break;
            case 2: v.y = 0.0f; v.z = -0.0f; break;
            case 3: v = normalized(v); break;
            case 4: v = v * 7.5f; break;
            case 5: v = {std::copysign(1.0f, v.x), 0.0f, 0.0f}; break;
            default: break;
        }
        const float sign = (random() & 1) ? 1.0f : -1.0f;
        uint32_t normalWord = 0xDEADBEEFu, tangentWord = 0;
        FakeBuilder builder;
        builder.at<uint32_t*>(kCodecNormalPointer) = &normalWord;
        const float normal[3] = {v.x, v.y, v.z};
        normalCodec(&builder, normal);
        builder.at<uint32_t*>(kCodecNormalPointer) = &tangentWord;
        const float tangent[4] = {v.x, v.y, v.z, sign};
        tangentCodec(&builder, tangent);
        ++cases;
        if (normalWord != packNormalUbyte4(v, false, 1.0f) || tangentWord != packNormalUbyte4(v, true, sign)) ++differing;
    }
    printf("codecs: %zu random normals and tangents, %zu differ from the stock functions\n", cases, differing);
    if (differing) fail("codecs", "the packed normal or tangent differs");
}

// A vertex with no bones in the .vtx never gets its weights stored (the store is skipped, the destination is left alone).
bool weightsMatch(uint32_t stockWord, const uint8_t* expected, const VtxVertex& vtxVertex) {
    if (vtxVertex.numBones == 0) return stockWord == 0;
    return stockWord == *reinterpret_cast<const uint32_t*>(expected);
}

// The vertex as model_prepare builds it from the .vvd, with the weights stored as stock stores them.
struct PreparedVertex {
    SourceVertex vertex;
    bool accepted;
};

PreparedVertex prepared(const VvdVertex& file, Vec4 tangent) {
    PreparedVertex out = {};
    SourceVertex& v = out.vertex;
    v.position = file.position;
    v.normal = file.normal;
    v.tangent = tangent;
    v.u = file.u;
    v.v = file.v;
    v.numBones = static_cast<uint8_t>(std::clamp<int>(file.numBones, 1, kMaxBonesPerVertex));
    for (int k = 0; k < v.numBones; ++k) {
        v.bone[k] = static_cast<uint8_t>(file.bone[k]);
        v.weight[k] = file.numBones ? file.weight[k] : 1.0f;
    }
    out.accepted = normalizeBoneWeights(v.weight, v.numBones, file.numBones);
    return out;
}

void testVertices(const StockStudioRender& stock, const PackLibrary& library, const std::vector<std::string>& paths, size_t wanted) {
    const StockAddVertex addVertex = stock.function<StockAddVertex>(0x18005E500);
    VertexLayout layout;
    std::string error;
    makeVertexLayout(kStockSkinnedFormat | vf::userData(4) | vf::kCompressed, &layout, &error);

    size_t models = 0, vertices = 0, refused = 0, differing = 0, rigidDiffering = 0;
    const size_t step = std::max<size_t>(1, paths.size() / (wanted * 2));
    for (size_t index = 0; index < paths.size() && models < wanted; index += step) {
        ModelFiles files;
        if (!library.loadModel(paths[index], files) || files.vtx.empty() || files.vvd.empty() || files.mdl.size() < sizeof(MdlHeader)) continue;
        MdlView mdl;
        VvdView vvd;
        VtxView vtx;
        if (!mdl.open(files.mdl.data(), files.mdl.size(), &error) || !vvd.open(files.vvd.data(), files.vvd.size(), &error) || !vtx.open(files.vtx.data(), files.vtx.size(), mdl, &error)) continue;
        VertexSource source;
        if (!source.open(vvd, &error)) continue;
        stage = "flat";
        // The model's vertices in LOD 0 order, as the cache hands them to stock.
        std::vector<VvdVertex> flat;
        std::vector<Vec4> flatTangents;
        int64_t flatCount = vvd.header().numLodVertexes[0];
        if (vvd.header().numFixups) {
            flatCount = 0;
            for (int f = 0; f < vvd.header().numFixups; ++f) flatCount += vvd.fixup(f)->numVertexes;
        }
        for (int64_t i = 0; i < flatCount && source.rawIndex(i) >= 0; ++i) {
            flat.push_back(source.vertex(source.rawIndex(i)));
            flatTangents.push_back(source.tangent(source.rawIndex(i)));
        }
        ++models;

        for (int b = 0; b < mdl.header().numBodyParts; ++b) {
            const MdlBodyPart* bodyPart = mdl.bodyPart(b);
            const VtxBodyPart* vtxBodyPart = vtx.bodyPart(b);
            for (int m = 0; bodyPart && vtxBodyPart && m < bodyPart->numModels; ++m) {
                const MdlModel* model = mdl.model(*bodyPart, m);
                const VtxModel* vtxModel = vtx.model(*vtxBodyPart, m);
                const VtxModelLod* vtxLod = vtxModel ? vtx.lod(*vtxModel, 0) : nullptr;
                if (!model || !vtxLod) continue;
                for (int k = 0; k < model->numMeshes; ++k) {
                    const VtxMesh* vtxMesh = vtx.mesh(*vtxLod, k);
                    const MdlMesh* meshInFile = mdl.mesh(*model, k);
                    if (!vtxMesh || !meshInFile) continue;
                    // The structures stock reads: the mesh (count, offset, the pointer to the model's vertex data) and that data.
                    alignas(16) uint8_t meshBytes[0x80] = {};
                    alignas(16) uint8_t modelDataBytes[0x80] = {};
                    uint8_t* modelData = modelDataBytes + 0x40;
                    const int32_t meshBase = model->vertexIndex / static_cast<int32_t>(sizeof(VvdVertex)) + meshInFile->vertexOffset;
                    std::memcpy(meshBytes + 8, &meshInFile->numVertices, 4);
                    std::memcpy(meshBytes + 0xC, &meshBase, 4);
                    const uint8_t* vertexPointer = reinterpret_cast<const uint8_t*>(flat.data());
                    const uint8_t* tangentPointer = source.hasTangents() ? reinterpret_cast<const uint8_t*>(flatTangents.data()) : nullptr;
                    int32_t zero = 0;
                    std::memcpy(modelData - 0x18, &zero, 4);
                    std::memcpy(modelData - 0x14, &zero, 4);
                    std::memcpy(modelData, &vertexPointer, 8);
                    std::memcpy(modelData + 8, &tangentPointer, 8);
                    std::memcpy(meshBytes + 0x54, &modelData, 8);
                    const void* meshVertexData = meshBytes + 0x30;

                    for (int g = 0; g < vtxMesh->numStripGroups; ++g) {
                        const VtxStripGroup* group = vtx.stripGroup(*vtxMesh, g);
                        const VtxVertex* vtxVertices = vtx.vertices(*group);
                        stage = "group";
                        for (int i = 0; i < group->numVerts; ++i, ++vertices) {
                            const VtxVertex& vtxVertex = vtxVertices[i];
                            const int64_t raw = source.rawIndex(meshBase + vtxVertex.origMeshVertId);
                            if (raw < 0) continue;
                            stage = "prepared";
                            const PreparedVertex ours = prepared(source.vertex(raw), source.tangent(raw));
                            uint8_t expected[256] = {};
                            if (layout.stride > sizeof expected) return;
                            packVertex(layout, ours.vertex, expected);

                            stage = "stock";
                            for (const bool skinned : {true, false}) {
                                FakeBuilder builder;
                                float position[3] = {}, texCoord[2] = {};
                                uint32_t normalWord = 0, colorWord = 0, weightWord = 0;
                                uint8_t boneBytes[8] = {};
                                builder.at<int32_t>(kPositionStride) = 12;
                                builder.at<int32_t>(kWeightStride) = 4;
                                builder.at<int32_t>(kBoneIndexStride) = 4;
                                builder.at<int32_t>(kNormalStride) = 4;
                                builder.at<int32_t>(kColorStride) = 4;
                                builder.at<int32_t>(kTexCoordStride) = 8;
                                builder.at<int32_t>(kCurrentVertex) = 0;
                                builder.at<float*>(kPositionPointer) = position;
                                builder.at<uint32_t*>(kNormalPointer) = &normalWord;
                                builder.at<float*>(kTexCoordPointer) = texCoord;
                                builder.at<uint32_t*>(kColorPointer) = &colorWord;
                                builder.at<int32_t>(kBoneWeightCount) = 2;
                                builder.at<uint32_t*>(kWeightBuffer) = &weightWord;
                                builder.at<uint8_t*>(kBoneIndexBuffer) = boneBytes;
                                const bool stockAccepted = addVertex(nullptr, nullptr, 0, &builder, &vtxVertex, meshInFile, meshVertexData, skinned);

                                if (skinned) {
                                    if (stockAccepted != ours.accepted) {
                                        ++differing;
                                        fail(paths[index], "a vertex is refused by one and not the other");
                                        continue;
                                    }
                                    if (!stockAccepted) {
                                        ++refused;
                                        continue;
                                    }
                                    const bool same = std::memcmp(position, expected + layout.position, sizeof position) == 0 && normalWord == *reinterpret_cast<uint32_t*>(expected + layout.normal) &&
                                                      colorWord == *reinterpret_cast<uint32_t*>(expected + layout.color) && std::memcmp(texCoord, expected + layout.texCoord[0], sizeof texCoord) == 0 &&
                                                      weightsMatch(weightWord, expected + layout.boneWeights, vtxVertex);
                                    if (!same) {
                                        if (differing < 3) printf("   pos %d normal %08x/%08x color %08x/%08x uv %d weights %08x/%08x\n", std::memcmp(position, expected + layout.position, sizeof position), normalWord, *reinterpret_cast<uint32_t*>(expected + layout.normal), colorWord, *reinterpret_cast<uint32_t*>(expected + layout.color), std::memcmp(texCoord, expected + layout.texCoord[0], sizeof texCoord), weightWord, *reinterpret_cast<uint32_t*>(expected + layout.boneWeights));
                                        ++differing;
                                        fail(paths[index], "a stored vertex differs");
                                    }
                                } else {
                                    // A rigid group's weights are one, zero, zero whatever the file says.
                                    SourceVertex rigid = ours.vertex;
                                    rigid.weight[0] = 1.0f;
                                    rigid.weight[1] = rigid.weight[2] = 0.0f;
                                    uint8_t rigidBytes[256] = {};
                                    packVertex(layout, rigid, rigidBytes);
                                    if (!weightsMatch(weightWord, rigidBytes + layout.boneWeights, vtxVertex)) ++rigidDiffering;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    printf("R_AddVertexToMesh: %zu models, %zu vertices (%zu refused by both), %zu differ, %zu rigid weights differ\n", models, vertices, refused, differing, rigidDiffering);
    if (rigidDiffering) fail("rigid", "a rigid group's weights differ");
}

}   // namespace

LONG WINAPI report(EXCEPTION_POINTERS* info) {
    printf("stage %s ", stage); printf("exception %08lx at %p reading %p\n", info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress, info->ExceptionRecord->NumberParameters > 1 ? (void*)info->ExceptionRecord->ExceptionInformation[1] : nullptr);
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(report);
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    size_t wanted = 300;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--game" && i + 1 < argc) gameDirectory = argv[++i];
        else if (std::string(argv[i]) == "--models" && i + 1 < argc) wanted = static_cast<size_t>(atoi(argv[++i]));
    }
    StockStudioRender stock;
    std::string error;
    if (!stock.load(gameDirectory, &error)) {
        printf("stock: not available (%s), the vertex packing is not compared\n", error.c_str());
        return 0;
    }
    printf("exe %p stock %p\n", (void*)GetModuleHandleA(nullptr), (void*)stock.function<uint8_t*>(0x180000000));
    testCodecs(stock);
    PackLibrary library;
    if (library.mount(defaultPacks(gameDirectory)) == 0) {
        printf("FAIL no packs: the game is not installed here\n");
        return 1;
    }
    testVertices(stock, library, library.modelPaths(), wanted);
    printf(failures ? "%d failures\n" : "all vertex checks hold\n", failures);
    return failures ? 1 : 0;
}
