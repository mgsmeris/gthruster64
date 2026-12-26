#include "mdl_view.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace sr {
namespace {

std::string describe(const char* format, ...) {
    char text[192];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof text, format, arguments);
    va_end(arguments);
    return text;
}

void setError(std::string* error, std::string text) {
    if (error) *error = std::move(text);
}

constexpr int kMaxSkinFamilies = 1024;   // far above any shipped model; keeps a corrupt count from walking millions of entries

}   // namespace

const char* ByteView::text(int64_t offset) const {
    if (offset < 0 || offset >= static_cast<int64_t>(size_)) return nullptr;
    const size_t available = size_ - static_cast<size_t>(offset);
    const uint8_t* start = data_ + offset;
    // memchr with the real limit: a view of unknown size is only used on text whose terminator is in memory.
    return memchr(start, 0, available) ? reinterpret_cast<const char*>(start) : nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// .mdl

bool MdlView::open(const void* data, size_t size, std::string* error) {
    bytes_ = ByteView(data, size);
    header_ = bytes_.one<MdlHeader>(0);
    if (!header_) {
        setError(error, "mdl: header does not fit");
        return false;
    }
    if (static_cast<uint32_t>(header_->id) != kMdlId) {
        setError(error, "mdl: bad id");
        return false;
    }
    if (header_->version < kMinVersion || header_->version > kMaxVersion) {
        setError(error, describe("mdl: version %d", header_->version));
        return false;
    }
    if (header_->length < 0 || static_cast<size_t>(header_->length) > size) {
        setError(error, describe("mdl: length %d beyond the %zu bytes given", header_->length, size));
        return false;
    }
    return true;
}

const MdlBodyPart* MdlView::bodyPart(int index) const {
    if (index < 0 || index >= header_->numBodyParts) return nullptr;
    return bytes_.one<MdlBodyPart>(int64_t{header_->bodyPartIndex} + int64_t{index} * sizeof(MdlBodyPart));
}

const MdlModel* MdlView::model(const MdlBodyPart& bodyPart, int index) const {
    if (index < 0 || index >= bodyPart.numModels) return nullptr;
    return bytes_.one<MdlModel>(bytes_.offsetOf(&bodyPart) + bodyPart.modelIndex + int64_t{index} * sizeof(MdlModel));
}

const MdlMesh* MdlView::mesh(const MdlModel& model, int index) const {
    if (index < 0 || index >= model.numMeshes) return nullptr;
    return bytes_.one<MdlMesh>(bytes_.offsetOf(&model) + model.meshIndex + int64_t{index} * sizeof(MdlMesh));
}

const MdlEyeball* MdlView::eyeball(const MdlModel& model, int index) const {
    if (index < 0 || index >= model.numEyeballs) return nullptr;
    return bytes_.one<MdlEyeball>(bytes_.offsetOf(&model) + model.eyeballIndex + int64_t{index} * sizeof(MdlEyeball));
}

const MdlFlex* MdlView::flex(const MdlMesh& mesh, int index) const {
    if (index < 0 || index >= mesh.numFlexes) return nullptr;
    return bytes_.one<MdlFlex>(bytes_.offsetOf(&mesh) + mesh.flexIndex + int64_t{index} * sizeof(MdlFlex));
}

const MdlTexture* MdlView::texture(int index) const {
    if (index < 0 || index >= header_->numTextures) return nullptr;
    return bytes_.one<MdlTexture>(int64_t{header_->textureIndex} + int64_t{index} * sizeof(MdlTexture));
}

const char* MdlView::textureName(int index) const {
    const MdlTexture* entry = texture(index);
    return entry ? bytes_.text(bytes_.offsetOf(entry) + entry->nameIndex) : nullptr;
}

const char* MdlView::cdTexture(int index) const {
    if (index < 0 || index >= header_->numCdTextures) return nullptr;
    const int32_t* offsets = bytes_.array<int32_t>(header_->cdTextureIndex, header_->numCdTextures);
    return offsets ? bytes_.text(offsets[index]) : nullptr;
}

const int16_t* MdlView::skinFamily(int family) const {
    if (family < 0 || family >= header_->numSkinFamilies) return nullptr;
    const int64_t row = int64_t{header_->numSkinRef} * sizeof(int16_t);
    return bytes_.array<int16_t>(int64_t{header_->skinIndex} + family * row, header_->numSkinRef);
}

const char* MdlView::name() const {
    if (header_->studioHdr2Index > 0) {
        // studiohdr2_t::sznameindex is its 6th int (+0x14), relative to the studiohdr2 itself.
        const int32_t* nameIndex = bytes_.one<int32_t>(int64_t{header_->studioHdr2Index} + 0x14);
        if (nameIndex && *nameIndex) {
            if (const char* name = bytes_.text(int64_t{header_->studioHdr2Index} + *nameIndex)) return name;
        }
    }
    return header_->name;
}

std::string MdlView::validate(MdlStats* stats) const {
    MdlStats local;
    MdlStats& counted = stats ? *stats : local;
    counted = MdlStats();
    const MdlHeader& h = *header_;

    if (h.numTextures < 0 || !bytes_.inside(h.textureIndex, h.numTextures, sizeof(MdlTexture)))
        return describe("textures: %d at %d do not fit", h.numTextures, h.textureIndex);
    for (int i = 0; i < h.numTextures; ++i)
        if (!textureName(i)) return describe("texture %d: name outside the file", i);
    counted.textures = h.numTextures;

    if (h.numCdTextures < 0 || !bytes_.inside(h.cdTextureIndex, h.numCdTextures, sizeof(int32_t)))
        return describe("cdtextures: %d at %d do not fit", h.numCdTextures, h.cdTextureIndex);
    for (int i = 0; i < h.numCdTextures; ++i)
        if (!cdTexture(i)) return describe("cdtexture %d: string outside the file", i);

    if (h.numSkinFamilies < 0 || h.numSkinFamilies > kMaxSkinFamilies || h.numSkinRef < 0)
        return describe("skin table: %d families of %d", h.numSkinFamilies, h.numSkinRef);
    for (int family = 0; family < h.numSkinFamilies; ++family) {
        const int16_t* row = skinFamily(family);
        if (!row && h.numSkinRef > 0) return describe("skin family %d does not fit", family);
        for (int slot = 0; slot < h.numSkinRef; ++slot)
            if (row[slot] < 0 || row[slot] >= h.numTextures) return describe("skin family %d slot %d: texture %d of %d", family, slot, row[slot], h.numTextures);
    }
    counted.skinFamilies = h.numSkinFamilies;

    if (h.numBodyParts < 0 || !bytes_.inside(h.bodyPartIndex, h.numBodyParts, sizeof(MdlBodyPart)))
        return describe("bodyparts: %d at %d do not fit", h.numBodyParts, h.bodyPartIndex);
    counted.bodyParts = h.numBodyParts;
    for (int b = 0; b < h.numBodyParts; ++b) {
        const MdlBodyPart* bodyPartEntry = bodyPart(b);
        if (!bodyPartEntry) return describe("bodypart %d does not fit", b);
        if (bodyPartEntry->numModels < 0 || !bytes_.inside(bytes_.offsetOf(bodyPartEntry) + bodyPartEntry->modelIndex, bodyPartEntry->numModels, sizeof(MdlModel)))
            return describe("bodypart %d: %d models at %d do not fit", b, bodyPartEntry->numModels, bodyPartEntry->modelIndex);
        for (int m = 0; m < bodyPartEntry->numModels; ++m) {
            const MdlModel* modelEntry = model(*bodyPartEntry, m);
            if (!modelEntry) return describe("bodypart %d model %d does not fit", b, m);
            ++counted.models;
            counted.vertices += modelEntry->numVertices;
            if (modelEntry->numMeshes < 0 || !bytes_.inside(bytes_.offsetOf(modelEntry) + modelEntry->meshIndex, modelEntry->numMeshes, sizeof(MdlMesh)))
                return describe("model %d/%d: %d meshes at %d do not fit", b, m, modelEntry->numMeshes, modelEntry->meshIndex);
            if (modelEntry->numEyeballs < 0 || !bytes_.inside(bytes_.offsetOf(modelEntry) + modelEntry->eyeballIndex, modelEntry->numEyeballs, sizeof(MdlEyeball)))
                return describe("model %d/%d: %d eyeballs at %d do not fit", b, m, modelEntry->numEyeballs, modelEntry->eyeballIndex);
            counted.eyeballs += modelEntry->numEyeballs;

            int64_t meshVertexSum = 0;
            for (int k = 0; k < modelEntry->numMeshes; ++k) {
                const MdlMesh* meshEntry = mesh(*modelEntry, k);
                if (!meshEntry) return describe("model %d/%d mesh %d does not fit", b, m, k);
                ++counted.meshes;
                meshVertexSum += meshEntry->numVertices;
                // The pointer slots of the file hold stale compiler values and are never read; the per-LOD counts are real.
                if (meshEntry->numLodVertexes[0] != meshEntry->numVertices ||
                    !std::is_sorted(std::rbegin(meshEntry->numLodVertexes), std::rend(meshEntry->numLodVertexes)))
                    ++counted.meshLodCountMismatch;
                if (meshEntry->material < 0 || meshEntry->material >= std::max(h.numSkinRef, 1))
                    return describe("mesh %d/%d/%d: skin slot %d of %d", b, m, k, meshEntry->material, h.numSkinRef);
                if (meshEntry->numVertices < 0 || meshEntry->vertexOffset < 0 ||
                    int64_t{meshEntry->vertexOffset} + meshEntry->numVertices > modelEntry->numVertices)
                    return describe("mesh %d/%d/%d: vertices %d+%d of the model's %d", b, m, k, meshEntry->vertexOffset, meshEntry->numVertices, modelEntry->numVertices);
                if (meshEntry->numFlexes < 0 || !bytes_.inside(bytes_.offsetOf(meshEntry) + meshEntry->flexIndex, meshEntry->numFlexes, sizeof(MdlFlex)))
                    return describe("mesh %d/%d/%d: %d flexes at %d do not fit", b, m, k, meshEntry->numFlexes, meshEntry->flexIndex);
                for (int f = 0; f < meshEntry->numFlexes; ++f) {
                    const MdlFlex* flexEntry = flex(*meshEntry, f);
                    if (!flexEntry) return describe("mesh %d/%d/%d flex %d does not fit", b, m, k, f);
                    const size_t animBytes = flexEntry->vertAnimType == 1 ? kMdlVertAnimWrinkleBytes : kMdlVertAnimBytes;
                    if (flexEntry->numVerts < 0 || !bytes_.inside(bytes_.offsetOf(flexEntry) + flexEntry->vertIndex, flexEntry->numVerts, animBytes))
                        return describe("mesh %d/%d/%d flex %d: %d vertex animations at %d do not fit", b, m, k, f, flexEntry->numVerts, flexEntry->vertIndex);
                    ++counted.flexes;
                }
            }
            if (meshVertexSum != modelEntry->numVertices) ++counted.meshVertexSumMismatch;
        }
    }

    if (h.numFlexDesc < 0 || !bytes_.inside(h.flexDescIndex, h.numFlexDesc, sizeof(int32_t)))
        return describe("flexdescs: %d at %d do not fit", h.numFlexDesc, h.flexDescIndex);
    if (h.numFlexRules < 0 || !bytes_.inside(h.flexRuleIndex, h.numFlexRules, kMdlFlexRuleBytes))
        return describe("flexrules: %d at %d do not fit", h.numFlexRules, h.flexRuleIndex);
    for (int r = 0; r < h.numFlexRules; ++r) {
        const int32_t* rule = bytes_.array<int32_t>(int64_t{h.flexRuleIndex} + int64_t{r} * kMdlFlexRuleBytes, 3);
        if (!rule || rule[1] < 0 || !bytes_.inside(bytes_.offsetOf(rule) + rule[2], rule[1], kMdlFlexOpBytes))
            return describe("flexrule %d: %d ops at %d do not fit", r, rule ? rule[1] : -1, rule ? rule[2] : -1);
    }

    if (h.studioHdr2Index < 0 || (h.studioHdr2Index > 0 && !bytes_.inside(h.studioHdr2Index, 1, 256)))
        return describe("studiohdr2 at %d does not fit", h.studioHdr2Index);
    return {};
}

// ---------------------------------------------------------------------------------------------------------------
// .vvd

bool VvdView::open(const void* data, size_t size, std::string* error) {
    bytes_ = ByteView(data, size);
    header_ = bytes_.one<VvdHeader>(0);
    if (!header_) {
        setError(error, "vvd: header does not fit");
        return false;
    }
    if (static_cast<uint32_t>(header_->id) != kVvdId) {
        setError(error, static_cast<uint32_t>(header_->id) == kVvdThinId ? "vvd: compressed vertex data (IDCV)" : "vvd: bad id");
        return false;
    }
    if (header_->version != kVvdVersion) {
        setError(error, describe("vvd: version %d", header_->version));
        return false;
    }
    if (header_->numLods < 1 || header_->numLods > kMaxLods) {
        setError(error, describe("vvd: %d LODs", header_->numLods));
        return false;
    }
    return true;
}

const VvdVertex* VvdView::vertices(int64_t* count) const {
    const int64_t total = header_->numLodVertexes[0];
    *count = total;
    return header_->vertexDataStart ? bytes_.array<VvdVertex>(header_->vertexDataStart, total) : nullptr;
}

const Vec4* VvdView::tangents(int64_t* count) const {
    const int64_t total = header_->numLodVertexes[0];
    *count = total;
    return header_->tangentDataStart ? bytes_.array<Vec4>(header_->tangentDataStart, total) : nullptr;
}

std::string VvdView::validate(VvdStats* stats) const {
    VvdStats local;
    VvdStats& counted = stats ? *stats : local;
    counted = VvdStats();
    const VvdHeader& h = *header_;
    const int64_t total = h.numLodVertexes[0];

    int64_t vertexCount = 0;
    if (!vertices(&vertexCount) || vertexCount != total) return describe("vertex block: %lld vertices at %d do not fit", static_cast<long long>(total), h.vertexDataStart);
    counted.flatVertices = total;
    if (h.tangentDataStart) {
        if (!tangents(&vertexCount)) return describe("tangent block: %lld at %d do not fit", static_cast<long long>(total), h.tangentDataStart);
        counted.hasTangents = true;
    }
    for (int lod = 1; lod < h.numLods; ++lod)
        if (h.numLodVertexes[lod] > total) return describe("LOD %d has %d vertices, LOD 0 has %lld", lod, h.numLodVertexes[lod], static_cast<long long>(total));

    if (h.numFixups < 0 || !bytes_.inside(h.fixupTableStart, h.numFixups, sizeof(VvdFixup)))
        return describe("fixup table: %d at %d does not fit", h.numFixups, h.fixupTableStart);
    counted.fixups = h.numFixups;
    if (h.numFixups == 0) return {};

    // A LOD's vertices are the runs of every fixup whose lod is at least that LOD (studio.h, CMDLCache::BuildAndCacheVertexData).
    int64_t perLod[kMaxLods] = {};
    for (int i = 0; i < h.numFixups; ++i) {
        const VvdFixup* fixupEntry = fixup(i);
        if (!fixupEntry || fixupEntry->lod < 0 || fixupEntry->numVertexes < 0 ||
            int64_t{fixupEntry->sourceVertexId} + fixupEntry->numVertexes > total)
            return describe("fixup %d: lod %d, %d vertices from %d of %lld", i, fixupEntry ? fixupEntry->lod : -1,
                            fixupEntry ? fixupEntry->numVertexes : -1, fixupEntry ? fixupEntry->sourceVertexId : -1, static_cast<long long>(total));
        for (int lod = 0; lod <= std::min(fixupEntry->lod, kMaxLods - 1); ++lod) perLod[lod] += fixupEntry->numVertexes;
    }
    for (int lod = 0; lod < h.numLods; ++lod)
        if (perLod[lod] != h.numLodVertexes[lod])
            return describe("LOD %d: the fixups give %lld vertices, the header says %d", lod, static_cast<long long>(perLod[lod]), h.numLodVertexes[lod]);
    return {};
}

size_t VvdView::extent() const {
    const VvdHeader& h = *header_;
    const int64_t total = h.numLodVertexes[0];
    int64_t end = static_cast<int64_t>(sizeof(VvdHeader));
    end = std::max(end, int64_t{h.fixupTableStart} + int64_t{h.numFixups} * static_cast<int64_t>(sizeof(VvdFixup)));
    if (h.vertexDataStart) end = std::max(end, int64_t{h.vertexDataStart} + total * static_cast<int64_t>(sizeof(VvdVertex)));
    if (h.tangentDataStart) end = std::max(end, int64_t{h.tangentDataStart} + total * static_cast<int64_t>(kVvdTangentBytes));
    return static_cast<size_t>(end);
}

// ---------------------------------------------------------------------------------------------------------------
// .vtx

bool VtxView::open(const void* data, size_t size, const MdlView& mdl, std::string* error) {
    bytes_ = ByteView(data, size);
    groupBytes_ = sizeof(VtxStripGroup);
    stripBytes_ = sizeof(VtxStrip);
    checksStripFlags_ = false;
    header_ = bytes_.one<VtxHeader>(0);
    if (!header_) {
        setError(error, "vtx: header does not fit");
        return false;
    }
    if (header_->version != kVtxVersion) {
        setError(error, describe("vtx: version %d", header_->version));
        return false;
    }
    if (header_->numLods < 1 || header_->numLods > kMaxLods) {
        setError(error, describe("vtx: %d LODs", header_->numLods));
        return false;
    }
    if (mdl.header().version > kLastShortVtxVersion && !fitsShortLayout(mdl)) {
        groupBytes_ += kVtxTopologyBytes;
        stripBytes_ += kVtxTopologyBytes;
        checksStripFlags_ = true;
    }
    return true;
}

// Read with the short strides: the groups' data lies in the order of the groups, and the strips of each group follow each other's indices.
bool VtxView::fitsShortLayout(const MdlView& mdl) const {
    const MdlHeader& header = mdl.header();
    for (int l = std::min<int>(header.rootLod, header_->numLods - 1); l < header_->numLods; ++l) {
        for (int b = 0; b < header.numBodyParts; ++b) {
            const MdlBodyPart* mdlBodyPart = mdl.bodyPart(b);
            const VtxBodyPart* bodyPartEntry = bodyPart(b);
            if (!mdlBodyPart || !bodyPartEntry) return false;
            for (int m = 0; m < mdlBodyPart->numModels; ++m) {
                const MdlModel* mdlModel = mdl.model(*mdlBodyPart, m);
                const VtxModel* modelEntry = model(*bodyPartEntry, m);
                const VtxModelLod* lodEntry = modelEntry ? lod(*modelEntry, l) : nullptr;
                if (!mdlModel || !lodEntry) return false;
                for (int k = 0; k < mdlModel->numMeshes; ++k) {
                    const VtxMesh* meshEntry = mesh(*lodEntry, k);
                    if (!meshEntry || !fitsShortLayout(*meshEntry)) return false;
                }
            }
        }
    }
    return true;
}

bool VtxView::fitsShortLayout(const VtxMesh& mesh) const {
    int32_t vertOffset = 0, indexOffset = 0, stripOffset = 0;
    for (int g = 0; g < mesh.numStripGroups; ++g) {
        const VtxStripGroup* group = stripGroup(mesh, g);
        if (!group || group->numVerts < 0 || group->numStrips < 0) return false;
        if (group->vertOffset < vertOffset || group->indexOffset < indexOffset || group->stripOffset < stripOffset) return false;
        vertOffset = group->vertOffset;
        indexOffset = group->indexOffset;
        stripOffset = group->stripOffset;
    }
    for (int g = 0; g < mesh.numStripGroups; ++g) {
        const VtxStripGroup* group = stripGroup(mesh, g);
        int64_t firstIndex = 0;
        for (int s = 0; s < group->numStrips; ++s) {
            const VtxStrip* stripEntry = strip(*group, s);
            if (!stripEntry || stripEntry->indexOffset != firstIndex) return false;
            firstIndex += stripEntry->numIndices;
        }
    }
    return true;
}

const VtxBodyPart* VtxView::bodyPart(int index) const {
    if (index < 0 || index >= header_->numBodyParts) return nullptr;
    return bytes_.one<VtxBodyPart>(int64_t{header_->bodyPartOffset} + int64_t{index} * sizeof(VtxBodyPart));
}

const VtxModel* VtxView::model(const VtxBodyPart& bodyPart, int index) const {
    if (index < 0 || index >= bodyPart.numModels) return nullptr;
    return bytes_.one<VtxModel>(bytes_.offsetOf(&bodyPart) + bodyPart.modelOffset + int64_t{index} * sizeof(VtxModel));
}

const VtxModelLod* VtxView::lod(const VtxModel& model, int index) const {
    if (index < 0 || index >= model.numLods) return nullptr;
    return bytes_.one<VtxModelLod>(bytes_.offsetOf(&model) + model.lodOffset + int64_t{index} * sizeof(VtxModelLod));
}

const VtxMesh* VtxView::mesh(const VtxModelLod& lod, int index) const {
    if (index < 0 || index >= lod.numMeshes) return nullptr;
    return bytes_.one<VtxMesh>(bytes_.offsetOf(&lod) + lod.meshOffset + int64_t{index} * sizeof(VtxMesh));
}

const VtxStripGroup* VtxView::stripGroup(const VtxMesh& mesh, int index) const {
    if (index < 0 || index >= mesh.numStripGroups) return nullptr;
    return bytes_.one<VtxStripGroup>(bytes_.offsetOf(&mesh) + mesh.stripGroupOffset + int64_t{index} * groupBytes_);
}

// The game looks for tristrips in the long layout with the stride of the short one. What it reads there decides, so that is read here too.
int VtxView::stripCount(const VtxStripGroup& group) const {
    if (!checksStripFlags_) return group.numStrips;
    const int64_t firstFlags = bytes_.offsetOf(&group) + group.stripOffset + static_cast<int64_t>(offsetof(VtxStrip, flags));
    for (int s = 0; s < group.numStrips; ++s) {
        const uint8_t* flags = bytes_.one<uint8_t>(firstFlags + int64_t{s} * sizeof(VtxStrip));
        if (!flags || *flags > kStripTriList) return 0;
    }
    return group.numStrips;
}

const VtxStrip* VtxView::strip(const VtxStripGroup& group, int index) const {
    if (index < 0 || index >= group.numStrips) return nullptr;
    return bytes_.one<VtxStrip>(bytes_.offsetOf(&group) + group.stripOffset + int64_t{index} * stripBytes_);
}

const VtxVertex* VtxView::vertices(const VtxStripGroup& group) const {
    return bytes_.array<VtxVertex>(bytes_.offsetOf(&group) + group.vertOffset, group.numVerts);
}

const VtxIndex* VtxView::indices(const VtxStripGroup& group) const {
    return bytes_.array<VtxIndex>(bytes_.offsetOf(&group) + group.indexOffset, group.numIndices);
}

const VtxBoneStateChange* VtxView::boneStateChanges(const VtxStrip& strip) const {
    return bytes_.array<VtxBoneStateChange>(bytes_.offsetOf(&strip) + strip.boneStateChangeOffset, strip.numBoneStateChanges);
}

std::string VtxView::validate(const MdlView& mdl, VtxStats* stats) const {
    VtxStats local;
    VtxStats& counted = stats ? *stats : local;
    counted = VtxStats();
    const VtxHeader& h = *header_;
    const MdlHeader& mh = mdl.header();

    if (h.checksum != mh.checksum) return describe("checksum %08x, the .mdl has %08x", static_cast<unsigned>(h.checksum), static_cast<unsigned>(mh.checksum));
    if (h.numBodyParts != mh.numBodyParts) return describe("%d body parts, the .mdl has %d", h.numBodyParts, mh.numBodyParts);
    if (h.numLods < 1 || h.numLods > kMaxLods) return describe("%d LODs", h.numLods);

    for (int b = 0; b < h.numBodyParts; ++b) {
        const VtxBodyPart* bodyPartEntry = bodyPart(b);
        const MdlBodyPart* mdlBodyPart = mdl.bodyPart(b);
        if (!bodyPartEntry || !mdlBodyPart) return describe("body part %d does not fit", b);
        if (bodyPartEntry->numModels != mdlBodyPart->numModels) return describe("body part %d: %d models, the .mdl has %d", b, bodyPartEntry->numModels, mdlBodyPart->numModels);
        for (int m = 0; m < bodyPartEntry->numModels; ++m) {
            const VtxModel* modelEntry = model(*bodyPartEntry, m);
            const MdlModel* mdlModel = mdl.model(*mdlBodyPart, m);
            if (!modelEntry || !mdlModel) return describe("model %d/%d does not fit", b, m);
            if (modelEntry->numLods != h.numLods) return describe("model %d/%d: %d LODs, the file has %d", b, m, modelEntry->numLods, h.numLods);
            for (int l = 0; l < modelEntry->numLods; ++l) {
                const VtxModelLod* lodEntry = lod(*modelEntry, l);
                if (!lodEntry) return describe("model %d/%d LOD %d does not fit", b, m, l);
                if (lodEntry->numMeshes != mdlModel->numMeshes) return describe("model %d/%d LOD %d: %d meshes, the .mdl has %d", b, m, l, lodEntry->numMeshes, mdlModel->numMeshes);
                for (int k = 0; k < lodEntry->numMeshes; ++k) {
                    const VtxMesh* meshEntry = mesh(*lodEntry, k);
                    const MdlMesh* mdlMesh = mdl.mesh(*mdlModel, k);
                    if (!meshEntry || !mdlMesh) return describe("mesh %d/%d/%d/%d does not fit", b, m, l, k);
                    ++counted.meshes;
                    for (int g = 0; g < meshEntry->numStripGroups; ++g) {
                        const VtxStripGroup* group = stripGroup(*meshEntry, g);
                        if (!group) return describe("strip group %d/%d/%d/%d/%d does not fit", b, m, l, k, g);
                        ++counted.stripGroups;
                        const VtxVertex* groupVertices = vertices(*group);
                        const VtxIndex* groupIndices = indices(*group);
                        if ((!groupVertices && group->numVerts) || (!groupIndices && group->numIndices))
                            return describe("strip group %d/%d/%d/%d/%d: %d vertices, %d indices do not fit", b, m, l, k, g, group->numVerts, group->numIndices);
                        for (int v = 0; v < group->numVerts; ++v)
                            if (groupVertices[v].origMeshVertId >= mdlMesh->numVertices)
                                return describe("strip group %d/%d/%d/%d/%d: vertex %d refers to mesh vertex %u of %d", b, m, l, k, g, v, groupVertices[v].origMeshVertId, mdlMesh->numVertices);
                        for (int i = 0; i < group->numIndices; ++i)
                            if (groupIndices[i].value >= group->numVerts)
                                return describe("strip group %d/%d/%d/%d/%d: index %d is %u of %d vertices", b, m, l, k, g, i, groupIndices[i].value, group->numVerts);
                        for (int s = 0, strips = stripCount(*group); s < strips; ++s) {
                            const VtxStrip* stripEntry = strip(*group, s);
                            if (!stripEntry) return describe("strip %d/%d/%d/%d/%d/%d does not fit", b, m, l, k, g, s);
                            ++counted.strips;
                            if (stripEntry->numIndices < 0 || stripEntry->indexOffset < 0 || int64_t{stripEntry->indexOffset} + stripEntry->numIndices > group->numIndices ||
                                stripEntry->numVerts < 0 || stripEntry->vertOffset < 0 || int64_t{stripEntry->vertOffset} + stripEntry->numVerts > group->numVerts)
                                return describe("strip %d/%d/%d/%d/%d/%d: indices %d+%d of %d, vertices %d+%d of %d", b, m, l, k, g, s, stripEntry->indexOffset,
                                                stripEntry->numIndices, group->numIndices, stripEntry->vertOffset, stripEntry->numVerts, group->numVerts);
                            if (stripEntry->numBoneStateChanges < 0 || (stripEntry->numBoneStateChanges && !boneStateChanges(*stripEntry)))
                                return describe("strip %d/%d/%d/%d/%d/%d: %d bone state changes do not fit", b, m, l, k, g, s, stripEntry->numBoneStateChanges);
                        }
                        counted.vertices += group->numVerts;
                        counted.indices += group->numIndices;
                    }
                }
            }
        }
    }
    return {};
}

size_t VtxView::extent() const {
    int64_t end = static_cast<int64_t>(sizeof(VtxHeader));
    const auto reach = [&](const void* start, int64_t bytes) { end = std::max(end, bytes_.offsetOf(start) + bytes); };
    const VtxHeader& h = *header_;
    reach(header_, h.materialReplacementListOffset + int64_t{h.numLods} * sizeof(VtxMaterialReplacementList));
    for (int b = 0; b < h.numBodyParts; ++b) {
        const VtxBodyPart* bodyPartEntry = bodyPart(b);
        if (!bodyPartEntry) continue;
        reach(bodyPartEntry, bodyPartEntry->modelOffset + int64_t{bodyPartEntry->numModels} * sizeof(VtxModel));
        for (int m = 0; m < bodyPartEntry->numModels; ++m) {
            const VtxModel* modelEntry = model(*bodyPartEntry, m);
            if (!modelEntry) continue;
            reach(modelEntry, modelEntry->lodOffset + int64_t{modelEntry->numLods} * sizeof(VtxModelLod));
            for (int l = 0; l < modelEntry->numLods; ++l) {
                const VtxModelLod* lodEntry = lod(*modelEntry, l);
                if (!lodEntry) continue;
                reach(lodEntry, lodEntry->meshOffset + int64_t{lodEntry->numMeshes} * sizeof(VtxMesh));
                for (int k = 0; k < lodEntry->numMeshes; ++k) {
                    const VtxMesh* meshEntry = mesh(*lodEntry, k);
                    if (!meshEntry) continue;
                    reach(meshEntry, meshEntry->stripGroupOffset + int64_t{meshEntry->numStripGroups} * groupBytes_);
                    for (int g = 0; g < meshEntry->numStripGroups; ++g) {
                        const VtxStripGroup* group = stripGroup(*meshEntry, g);
                        if (!group) continue;
                        reach(group, group->vertOffset + int64_t{group->numVerts} * sizeof(VtxVertex));
                        reach(group, group->indexOffset + int64_t{group->numIndices} * sizeof(VtxIndex));
                        reach(group, group->stripOffset + int64_t{group->numStrips} * stripBytes_);
                        for (int s = 0; s < group->numStrips; ++s) {
                            const VtxStrip* stripEntry = strip(*group, s);
                            if (stripEntry) reach(stripEntry, stripEntry->boneStateChangeOffset + int64_t{stripEntry->numBoneStateChanges} * sizeof(VtxBoneStateChange));
                        }
                    }
                }
            }
        }
    }
    return static_cast<size_t>(end);
}

}   // namespace sr
