#include "model_finish.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>

namespace sr {

namespace {

constexpr uint32_t kHeaderUsesEnvCubemap = 0x00000002;
constexpr uint32_t kHeaderUsesFrameBuffer = 0x00000020;
constexpr uint32_t kHeaderUsesBumpmapping = 0x00000080;
constexpr uint32_t kHeaderObsoleteMaterials = 0x00000200;
constexpr char kObsoleteMaterial[] = "models/obsolete/obsolete";

std::string joinPath(const char* directory, const char* name) {
    std::string path = directory;
    while (!path.empty() && (path.front() == '/' || path.front() == '\\')) path.erase(path.begin());
    if (!path.empty() && path.back() != '/' && path.back() != '\\') path += '/';
    while (*name == '/' || *name == '\\') ++name;
    return path + name;
}

const char* text(const char* string) { return string ? string : ""; }   // null when it lies outside the file

// Stock walks the model's cd-texture directories and keeps the first real material; when none is, it keeps the last
// (the error material) and, to get the warning printed, looks every directory up again with complaints on (063100).
// Material errors do not create a material of their own: the model keeps the error material.
// Whether a material is an error is known only after its load, so the search stops at a material that is being loaded: false then,
// unless `wait` is set. `search->found` is the answer when it is true.
bool searchTexture(const MdlView& mdl, MaterialSource& source, int texture, TextureSearch* search, bool wait, bool complain) {
    // Once more after the load it started has ended: only then a material that is a part of a page names the page, which has its own.
    constexpr int kLoadsAskedFor = 2;
    const auto found = [&](const char* path) {
        void* const material = wait ? nullptr : source.lookUp(path);
        if (!material) {
            search->found = source.findMaterial(path);
            return true;
        }
        if (source.loading(material, false)) return false;
        while (search->asked < kLoadsAskedFor) {
            ++search->asked;
            if (source.loading(material, true)) return false;
        }
        search->found = source.describe(material);
        search->asked = 0;
        return true;
    };
    const char* name = text(mdl.textureName(texture));
    if (mdl.header().flags & kHeaderObsoleteMaterials) return found(kObsoleteMaterial);
    if (mdl.header().numCdTextures == 0) return found(name);
    for (; search->directory < mdl.header().numCdTextures; ++search->directory) {
        if (!found(joinPath(text(mdl.cdTexture(search->directory)), name).c_str())) return false;
        if (!search->found.isError && search->found.material) return true;
    }
    if (complain) {
        const std::string prefix = std::string(mdl.name()) + " : ";
        for (int dir = 0; dir < mdl.header().numCdTextures; ++dir) source.reportMissing(joinPath(text(mdl.cdTexture(dir)), name).c_str(), prefix.c_str());
    }
    return true;
}

uint32_t headerFlagsOf(const MaterialInfo& info) {
    return (info.usesEnvCubemap ? kHeaderUsesEnvCubemap : 0) | (info.usesFrameBuffer ? kHeaderUsesFrameBuffer : 0) | (info.usesBumpmap ? kHeaderUsesBumpmapping : 0);
}

bool fail(std::string* error, const char* reason) {
    if (error) *error = reason;
    return false;
}

// The engine sums numVertices over every group of every mesh to check a static prop's lighting file against the model
// (engine.dll 110540, 10B330), so the count must be the .vtx's, not the larger one of re-striped batches. It then lights the
// prop per .vtx vertex through groupIndexToMeshIndex into the colour mesh colorMeshId names (10EFE0). Stock numbers the colour
// meshes with one counter per model, over the LODs from the root, their meshes and their groups (studiorender 63570, 648E2):
// `nextColorMesh` carries it from LOD to LOD, and the draw finds a group's colour mesh by the same number.
void buildStockTree(LodGeometry& built, size_t numMeshes, int32_t* nextColorMesh, std::vector<StudioMeshData>* meshes, std::vector<StudioMeshGroup>* groups) {
    groups->assign(built.groups.size(), StudioMeshGroup{});
    for (size_t g = 0; g < built.groups.size(); ++g) {
        HwGroup& group = built.groups[g];
        StudioMeshGroup& stock = (*groups)[g];
        stock.numStrips = static_cast<int32_t>(group.numRanges);
        stock.flags = group.flags;
        stock.numVertices = static_cast<int32_t>(group.sourceVertexCount);
        if (group.sourceVertexCount) stock.groupIndexToMeshIndex = built.meshVertexMap.data() + group.firstMeshVertex;
        group.colorMeshId = (*nextColorMesh)++;
        stock.colorMeshId = static_cast<int16_t>(group.colorMeshId);
    }
    meshes->assign(numMeshes, StudioMeshData{});
    for (size_t m = 0; m < numMeshes; ++m) {
        (*meshes)[m].numGroups = static_cast<int32_t>(built.meshes[m].numGroups);
        (*meshes)[m].groups = built.meshes[m].numGroups ? groups->data() + built.meshes[m].firstGroup : nullptr;
    }
}

// The largest value the 16-bit fixed-point deltas of a morph hold, with a margin for the rounding of the encoding.
constexpr float kMorphFixedRange = 32000.0f;

// The flex vertices of one group, split by the range each lies in. A range reaches the vertices from its base vertex up to the next range's.
void addRangeMorphs(const LodData& lod, const std::vector<FlexRecord>& records, const BlobGroup& placed, const GeometryBlob& blob, std::vector<RangeMorph>* morphs) {
    const GroupData& source = lod.groups[placed.group];
    if (!source.numFlexDeltas || !placed.numRanges) return;
    std::vector<uint32_t> bases;
    for (uint32_t r = 0; r < placed.numRanges; ++r) bases.push_back(blob.ranges[placed.firstRange + r].baseVertex);
    std::sort(bases.begin(), bases.end());
    bases.erase(std::unique(bases.begin(), bases.end()), bases.end());
    const size_t first = morphs->size();
    for (const uint32_t base : bases) {
        RangeMorph morph;
        morph.group = placed.group;
        morph.baseVertex = base;
        morphs->push_back(std::move(morph));
    }
    std::vector<float> largest(bases.size(), 0.0f);
    for (uint32_t d = 0; d < source.numFlexDeltas; ++d) {
        const FlexDelta& delta = lod.flexDeltas[source.firstFlexDelta + d];
        const FlexRecord& flex = records[delta.record];
        const uint32_t vertex = placed.firstVertex + delta.vertex;
        const auto above = std::upper_bound(bases.begin(), bases.end(), vertex);
        const size_t slot = above == bases.begin() ? 0 : static_cast<size_t>(above - bases.begin()) - 1;
        RangeMorph& morph = (*morphs)[first + slot];
        FlexVertex out{vertex >= morph.baseVertex ? vertex - morph.baseVertex : 0u, delta.record, delta.speed, delta.side,
                       {delta.position.x * flex.scale, delta.position.y * flex.scale, delta.position.z * flex.scale},
                       {delta.normal.x * flex.scale, delta.normal.y * flex.scale, delta.normal.z * flex.scale}, flex.wrinkle ? delta.wrinkle * flex.scale : 0.0f};
        for (const float value : {out.position[0], out.position[1], out.position[2], out.normal[0], out.normal[1], out.normal[2], out.wrinkle})
            largest[slot] = std::max(largest[slot], std::fabs(value));
        morph.wrinkle = morph.wrinkle || flex.wrinkle;
        morph.firstTarget = morph.vertices.empty() ? delta.record : std::min<uint32_t>(morph.firstTarget, delta.record);
        morph.endTarget = std::max<uint32_t>(morph.endTarget, delta.record + 1u);
        morph.vertices.push_back(out);
    }
    for (size_t slot = 0; slot < bases.size(); ++slot) {
        if (largest[slot] > 0.0f) (*morphs)[first + slot].fixedScale = kMorphFixedRange / largest[slot];
    }
    // A range no flexed vertex falls in has no morph.
    morphs->erase(std::remove_if(morphs->begin() + static_cast<std::ptrdiff_t>(first), morphs->end(), [](const RangeMorph& morph) { return morph.vertices.empty(); }), morphs->end());
}

}   // namespace

HardwareModel* hardwareModelOf(StudioHardwareData* hardwareData) {
    static_assert(offsetof(HardwareModel, lods) == 0, "unloadModel finds the object from its lods array");
    return hardwareData && hardwareData->lods ? reinterpret_cast<HardwareModel*>(hardwareData->lods) : nullptr;
}

void HardwareModel::holdMaterials(MaterialSource& source, int perMaterial) {
    materialSource = &source;
    materialHolds = perMaterial;
    for (void* material : materials)
        for (int held = 0; material && held < perMaterial; ++held) source.retain(material);
}

void HardwareModel::releaseMaterials() {
    if (!materialSource) return;
    for (void* material : materials)
        for (int held = 0; material && held < materialHolds; ++held) materialSource->release(material);
    materialSource = nullptr;
}

void unloadModel(StudioHardwareData* hardwareData) {
    HardwareModel* model = hardwareModelOf(hardwareData);
    if (!model) return;
    delete model;
    *hardwareData = StudioHardwareData{};
}

MaterialInfo resolveMaterial(const MdlView& mdl, MaterialSource& materials, int texture, uint32_t* headerFlags, bool complain) {
    TextureSearch search;
    searchTexture(mdl, materials, texture, &search, true, complain);
    *headerFlags |= headerFlagsOf(search.found);
    return search.found;
}

bool tryResolveMaterial(const MdlView& mdl, MaterialSource& materials, int texture, TextureSearch* search, MaterialInfo* info, uint32_t* headerFlags) {
    if (!searchTexture(mdl, materials, texture, search, false, true)) return false;
    *info = search->found;
    *headerFlags |= headerFlagsOf(*info);
    return true;
}

void requestMaterial(const MdlView& mdl, MaterialSource& materials, int texture) {
    // Whether the walk goes on to the next directory: only past an error that is loaded.
    const auto isError = [&](const char* path) {
        void* const material = materials.lookUp(path);
        return material && !materials.loading(material, true) && materials.describe(material).isError;
    };
    const char* name = text(mdl.textureName(texture));
    if (mdl.header().flags & kHeaderObsoleteMaterials) {
        isError(kObsoleteMaterial);
        return;
    }
    if (mdl.header().numCdTextures == 0) isError(name);
    for (int dir = 0; dir < mdl.header().numCdTextures; ++dir)
        if (!isError(joinPath(text(mdl.cdTexture(dir)), name).c_str())) return;
}

std::vector<GeometryJob> planGeometry(const MdlView& mdl, const ModelData& data, const std::vector<MaterialInfo>& infos) {
    const MdlHeader& header = mdl.header();
    const bool skinned = data.numBones > 1;
    std::vector<GeometryJob> jobs;
    for (int lodIndex = data.rootLod; lodIndex < data.numLods; ++lodIndex) {
        const LodData& lod = data.lods[static_cast<size_t>(lodIndex)];
        // A group's format is the union of what its material asks for in every skin family, completed.
        std::map<VertexFormat, std::vector<uint32_t>> byFormat;
        for (uint32_t g = 0; g < lod.groups.size(); ++g) {
            VertexFormat requested = 0;
            for (int family = 0; family < header.numSkinFamilies; ++family) {
                const int16_t* row = mdl.skinFamily(family);
                const int slot = lod.groups[g].textureSlot;
                const int texture = row && slot >= 0 && slot < header.numSkinRef ? row[slot] : 0;
                if (texture >= 0 && texture < header.numTextures) requested |= infos[static_cast<size_t>(texture)].vertexFormat;
            }
            byFormat[completeFormat(requested, skinned)].push_back(g);
        }
        for (auto& [format, groups] : byFormat) jobs.push_back({lodIndex, format, std::move(groups)});
    }
    return jobs;
}

void runGeometryJob(const ModelData& data, const GeometryJob& job, GeometryService& geometry, GeometryOutput* output) {
    const LodData& lod = data.lods[static_cast<size_t>(job.lod)];
    VertexLayout layout;
    if (!makeVertexLayout(job.format, &layout, &output->error)) return;
    if (!packGeometry(lod, job.groups, layout, &output->blob)) {
        output->error = "a LOD is too large to pack";
        return;
    }
    GeometryDesc desc;
    desc.layout = layout;
    desc.vertexCount = output->blob.vertexCount;
    desc.indexCount = output->blob.indexCount;
    desc.indexOffset = output->blob.indexOffset;
    desc.nearest = job.lod == data.rootLod;
    for (const BlobGroup& placed : output->blob.groups) addRangeMorphs(lod, data.flexRecords, placed, output->blob, &desc.morphs);
    output->vertexBytes = output->blob.indexOffset;
    output->indexBytes = output->blob.bytes.size() - output->blob.indexOffset;
    output->handle = geometry.createGeometry(desc, std::move(output->blob.bytes));
    output->ok = true;
}

bool publishModel(const MdlView& mdl, ModelData&& data, const std::vector<MaterialInfo>& infos, const std::vector<GeometryJob>& jobs,
                  std::vector<GeometryOutput>&& outputs, MaterialSource& materials, GeometryService& geometry, StudioHardwareData* hardwareData,
                  FinishResult* result, std::string* error) {
    const MdlHeader& header = mdl.header();
    auto model = std::make_unique<HardwareModel>(&geometry);
    model->materials.resize(infos.size());
    model->materialFlags.resize(infos.size());
    model->materialTranslucent.resize(infos.size());
    model->materialNoDecal.resize(infos.size());
    for (size_t t = 0; t < infos.size(); ++t) {
        model->materialTranslucent[t] = infos[t].translucent;
        model->materialNoDecal[t] = infos[t].noDecal;
        model->materials[t] = infos[t].material;
        model->materialFlags[t] = infos[t].mouthShader ? 1 : 0;
    }

    // Hand every created geometry to the model first, so a failure anywhere below releases them through its destructor.
    for (size_t j = 0; j < jobs.size(); ++j)
        if (outputs[j].handle != kNoGeometry) model->lodGeometry[static_cast<size_t>(jobs[j].lod)].geometries.push_back(outputs[j].handle);
    for (const GeometryOutput& output : outputs)
        if (!output.ok) return fail(error, output.error.empty() ? "a geometry job failed" : output.error.c_str());

    for (int lodIndex = data.rootLod; lodIndex < data.numLods; ++lodIndex) {
        const LodData& lod = data.lods[static_cast<size_t>(lodIndex)];
        LodGeometry& built = model->lodGeometry[static_cast<size_t>(lodIndex)];
        built.geometries.clear();   // refilled below in job order, which numbers the HwGroup::geometry slots
        built.groups.resize(lod.groups.size());
        built.meshes.assign(static_cast<size_t>(data.numMeshes), MeshSpan{});
        for (uint32_t g = 0; g < lod.groups.size(); ++g) {
            MeshSpan& span = built.meshes[static_cast<size_t>(lod.groups[g].meshId)];
            if (span.numGroups == 0) span.firstGroup = g;
            ++span.numGroups;
        }
    }
    for (size_t j = 0; j < jobs.size(); ++j) {
        const LodData& lod = data.lods[static_cast<size_t>(jobs[j].lod)];
        LodGeometry& built = model->lodGeometry[static_cast<size_t>(jobs[j].lod)];
        const GeometryOutput& output = outputs[j];
        built.geometries.push_back(output.handle);
        ++result->geometries;
        result->vertexBytes += output.vertexBytes;
        result->indexBytes += output.indexBytes;
        for (const BlobGroup& placed : output.blob.groups) {
            const GroupData& source = lod.groups[placed.group];
            HwGroup& group = built.groups[placed.group];
            group.geometry = static_cast<uint32_t>(built.geometries.size() - 1);
            group.firstRange = static_cast<uint32_t>(built.ranges.size());
            group.numRanges = placed.numRanges;
            for (uint32_t r = 0; r < placed.numRanges; ++r) {
                const BlobRange& range = output.blob.ranges[placed.firstRange + r];
                built.ranges.push_back({range.baseVertex, range.firstIndex, range.indexCount, range.palette, range.weightClass});
            }
            group.flags = source.flags;
            group.textureSlot = source.textureSlot;
            group.bodyPart = source.bodyPart;
            group.model = source.model;
            group.mesh = source.mesh;
            group.vertexCount = source.vertexCount;
            group.sourceVertexCount = source.sourceVertexCount;
            group.firstMeshVertex = source.firstMeshVertex;
            group.eyeball = source.eyeball;
            group.triangleCount = source.triangleCount;
            group.firstFlexDelta = source.firstFlexDelta;
            group.numFlexDeltas = source.numFlexDeltas;
        }
    }
    int32_t nextColorMesh = 0;
    for (int lodIndex = data.rootLod; lodIndex < data.numLods; ++lodIndex) {
        LodGeometry& built = model->lodGeometry[static_cast<size_t>(lodIndex)];
        LodData& source = data.lods[static_cast<size_t>(lodIndex)];
        built.flexDeltas = std::move(source.flexDeltas);
        built.meshVertexMap = std::move(source.meshVertexMap);
        built.decalBoneRemap = std::move(source.decalBoneRemap);
        buildStockTree(built, static_cast<size_t>(data.numMeshes), &nextColorMesh, &model->stockMeshes[static_cast<size_t>(lodIndex)], &model->stockGroups[static_cast<size_t>(lodIndex)]);
    }
    model->palettes = std::move(data.palettes);
    model->eyes = std::move(data.eyes);
    model->body = std::move(data.body);
    model->numBones = data.numBones;
    model->bonePoses = std::move(data.bonePoses);
    model->boneReach = std::move(data.boneReach);
    model->boneFlexReach = std::move(data.boneFlexReach);
    model->meshLow = data.meshLow;
    model->meshHigh = data.meshHigh;
    model->flexRecords = std::move(data.flexRecords);

    result->resident = true;
    for (const LodGeometry& lod : model->lodGeometry)
        for (const GeometryHandle handle : lod.geometries) result->resident = result->resident && geometry.isResident(handle);

    for (int lodIndex = 0; lodIndex < data.numLods; ++lodIndex) {
        StudioLodData& stock = model->lods[static_cast<size_t>(lodIndex)];
        LodGeometry& built = model->lodGeometry[static_cast<size_t>(lodIndex)];
        stock.hwMorphDecalBoneRemap = built.decalBoneRemap.empty() ? nullptr : built.decalBoneRemap.data();
        stock.decalBoneCount = data.lods[static_cast<size_t>(lodIndex)].decalBoneCount;
        stock.meshData = model->stockMeshes[static_cast<size_t>(lodIndex)].data();
        stock.switchPoint = data.lods[static_cast<size_t>(lodIndex)].switchPoint;
        stock.numMaterials = header.numTextures;
        stock.materials = model->materials.empty() ? nullptr : model->materials.data();
        stock.materialFlags = model->materialFlags.empty() ? nullptr : model->materialFlags.data();
    }
    hardwareData->rootLod = data.rootLod;
    hardwareData->numLods = data.numLods;
    hardwareData->numStudioMeshes = data.numMeshes;
    hardwareData->lods = model->lods.data();
    // Taken last: nothing fails from here on, so a model that was not published holds none.
    model->holdMaterials(materials, data.numLods - data.rootLod);
    model.release();
    return true;
}

bool finishModel(const MdlView& mdl, ModelData&& data, MaterialSource& materials, GeometryService& geometry,
                 StudioHardwareData* hardwareData, FinishResult* result, std::string* error) {
    *result = FinishResult();
    std::vector<MaterialInfo> infos(static_cast<size_t>(mdl.header().numTextures));
    for (int t = 0; t < mdl.header().numTextures; ++t) infos[static_cast<size_t>(t)] = resolveMaterial(mdl, materials, t, &result->headerFlagsToSet);

    const std::vector<GeometryJob> jobs = planGeometry(mdl, data, infos);
    std::vector<GeometryOutput> outputs(jobs.size());
    for (size_t j = 0; j < jobs.size(); ++j) runGeometryJob(data, jobs[j], geometry, &outputs[j]);
    return publishModel(mdl, std::move(data), infos, jobs, std::move(outputs), materials, geometry, hardwareData, result, error);
}

}   // namespace sr
