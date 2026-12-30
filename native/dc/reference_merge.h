// The merge of virtual models as it was written over the names themselves, for comparison with the one over their numbers
// (virtual_model.cpp): every sequence and animation is looked up by its lower case text, every bone compared with every bone.
#pragma once
#include "virtual_model.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace dctest::reference {

using namespace g64dc;

class ReferenceModel {
public:
    static std::unique_ptr<ReferenceModel> build(MdlHandle rootHandle, uint8_t* rootHeader, size_t rootSize, const IncludeResolver& resolve);

    const void* image() const { return image_; }
    const std::vector<MdlHandle>& includes() const { return includes_; }

private:
    struct Merge;
    ReferenceModel() = default;

    alignas(16) uint8_t image_[virtualmodel::Size] = {};
    std::vector<MdlHandle> includes_;
    std::vector<uint16_t> autoplay_;
    std::vector<std::unique_ptr<uint8_t[]>> storage_;
};

namespace {

// Offsets inside the tables the merge reads (SDK studio.h, 32-bit on-disk layout; strides are in stride::).
namespace entry {
constexpr size_t SeqLabel = 4, SeqFlags = 12, SeqActivity = 16;
constexpr size_t AnimName = 4;
constexpr size_t AttachmentName = 0, AttachmentLocalBone = 8;
constexpr size_t PoseName = 0, PoseStart = 8, PoseEnd = 12;
constexpr size_t BoneName = 0, BoneParent = 4, BoneFlags = 0xA0;
constexpr size_t IkLockChain = 0;
constexpr size_t IkChainLinkIndex = 12, IkLinkKneeDir = 4;
constexpr size_t IncludeModelName = 4;
constexpr size_t Hdr2LinearBoneIndex = 16, LinearBoneFlagsIndex = 4;
}   // namespace entry

constexpr uint32_t kSeqAutoplay = 0x0008;
constexpr uint32_t kSeqOverride = 0x0800;
constexpr uint32_t kBoneUsedByAttachment = 0x00000200;
constexpr int kMaxIncludesPerModel = 64;   // the SDK's stack list

// Read and write access to one header image, with the bounds of the image on every access.
class Header {
public:
    Header() = default;
    Header(uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool valid() const { return data_ != nullptr; }
    int32_t i32(size_t offset) const {
        int32_t value = 0;
        if (offset <= size_ && size_ - offset >= 4) std::memcpy(&value, data_ + offset, 4);
        return value;
    }
    uint32_t u32(size_t offset) const { return static_cast<uint32_t>(i32(offset)); }
    float f32(size_t offset) const {
        float value = 0;
        if (offset <= size_ && size_ - offset >= 4) std::memcpy(&value, data_ + offset, 4);
        return value;
    }
    void setU32(size_t offset, uint32_t value) {
        if (offset <= size_ && size_ - offset >= 4) std::memcpy(data_ + offset, &value, 4);
    }
    void setF32(size_t offset, float value) {
        if (offset <= size_ && size_ - offset >= 4) std::memcpy(data_ + offset, &value, 4);
    }
    // A table entry: where entry `index` of a table with `stride` starts, given the table's header field.
    size_t at(size_t indexField, int index, size_t stride) const {
        return static_cast<size_t>(static_cast<int64_t>(i32(indexField)) + static_cast<int64_t>(index) * static_cast<int64_t>(stride));
    }
    // The NUL terminated string at `offset` (empty when it leaves the image or is not terminated).
    const char* text(int64_t offset) const {
        if (offset < 0 || static_cast<uint64_t>(offset) >= size_) return "";
        const char* start = reinterpret_cast<const char*>(data_) + offset;
        return std::memchr(start, 0, size_ - static_cast<size_t>(offset)) ? start : "";
    }
    // A name stored as an offset relative to its own entry.
    const char* entryText(size_t entryOffset, size_t field) const { return text(static_cast<int64_t>(entryOffset) + i32(entryOffset + field)); }

    // The entry count of a table, or 0 when the table does not lie inside the image (the header comes from disk).
    int count(size_t countField, size_t indexField, size_t stride) const {
        const int32_t entries = i32(countField), start = i32(indexField);
        if (entries <= 0 || start < 0 || static_cast<size_t>(start) > size_) return 0;
        return static_cast<size_t>(entries) <= (size_ - static_cast<size_t>(start)) / stride ? entries : 0;
    }

private:
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

std::string lowered(const char* text) {
    std::string result(text);
    for (char& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

bool sameName(const char* a, const char* b) { return _stricmp(a, b) == 0; }

struct VirtualSequence {
    int32_t flags, activity, group, index;
};
struct VirtualGeneric {
    int32_t group, index;
};

struct Group {
    MdlHandle handle = kInvalidMdlHandle;
    Header header;
    std::vector<int32_t> boneMap, masterBone, masterSeq, masterAnim, masterAttachment, masterPose, masterNode;
};

}   // namespace

struct ReferenceModel::Merge {
    std::vector<Group> groups;
    std::vector<VirtualSequence> seq;
    std::vector<VirtualGeneric> anim, attachment, pose, node, ikLock;
    std::unordered_map<std::string, int> seqByName, animByName;
    const IncludeResolver* resolve = nullptr;
    std::vector<MdlHandle> includeHandles;
    std::vector<MdlHandle> mergePath;   // the root and the includes being merged into it, outermost first

    void appendModels(int group);
    void appendSequences(int group);
    void appendAnimations(int group);
    void appendBoneMap(int group);
    void appendAttachments(int group);
    void appendPoseParameters(int group);
    void appendNodes(int group);
    void appendIkLocks(int group);

    const Header& header(int group) const { return groups[static_cast<size_t>(group)].header; }
    std::vector<int32_t>& masters(int group, std::vector<int32_t> Group::*member) { return groups[static_cast<size_t>(group)].*member; }
    const char* seqLabel(int group, int index) const {
        const Header& h = header(group);
        return h.entryText(h.at(hdr::LocalSeqIndex, index, stride::LocalSeq), entry::SeqLabel);
    }
    const char* animName(int group, int index) const {
        const Header& h = header(group);
        return h.entryText(h.at(hdr::LocalAnimIndex, index, stride::LocalAnim), entry::AnimName);
    }
    uint32_t seqFlags(int group, int index) const {
        const Header& h = header(group);
        return h.u32(h.at(hdr::LocalSeqIndex, index, stride::LocalSeq) + entry::SeqFlags);
    }
};

void ReferenceModel::Merge::appendSequences(int group) {
    const Header& h = header(group);
    const int localCount = h.count(hdr::NumLocalSeq, hdr::LocalSeqIndex, stride::LocalSeq);
    const int numCheck = static_cast<int>(seq.size());
    std::vector<int32_t>& master = masters(group, &Group::masterSeq);
    master.assign(static_cast<size_t>(localCount), 0);
    for (int j = 0; j < localCount; ++j) {
        const size_t desc = h.at(hdr::LocalSeqIndex, j, stride::LocalSeq);
        const auto found = seqByName.find(lowered(seqLabel(group, j)));
        int k = found != seqByName.end() ? found->second : numCheck;
        const VirtualSequence local = {static_cast<int32_t>(h.u32(desc + entry::SeqFlags)), h.i32(desc + entry::SeqActivity), group, j};
        if (k == numCheck) {
            k = static_cast<int>(seq.size());
            seq.push_back(local);
        } else if (seqFlags(seq[static_cast<size_t>(k)].group, seq[static_cast<size_t>(k)].index) & kSeqOverride) {
            seq[static_cast<size_t>(k)] = local;   // the one in memory is a forward declaration
        }
        master[static_cast<size_t>(j)] = k;
    }
    for (size_t j = static_cast<size_t>(numCheck); j < seq.size(); ++j)
        seqByName.emplace(lowered(seqLabel(seq[j].group, seq[j].index)), static_cast<int>(j));
}

void ReferenceModel::Merge::appendAnimations(int group) {
    const Header& h = header(group);
    const int localCount = h.count(hdr::NumLocalAnim, hdr::LocalAnimIndex, stride::LocalAnim);
    const int numCheck = static_cast<int>(anim.size());
    std::vector<int32_t>& master = masters(group, &Group::masterAnim);
    master.assign(static_cast<size_t>(localCount), 0);
    for (int j = 0; j < localCount; ++j) {
        const auto found = animByName.find(lowered(animName(group, j)));
        int k = found != animByName.end() ? found->second : numCheck;
        if (k == numCheck) {
            k = static_cast<int>(anim.size());
            anim.push_back({group, j});
        }
        master[static_cast<size_t>(j)] = k;
    }
    for (size_t j = static_cast<size_t>(numCheck); j < anim.size(); ++j)
        animByName.emplace(lowered(animName(anim[j].group, anim[j].index)), static_cast<int>(j));
}

void ReferenceModel::Merge::appendBoneMap(int group) {
    const Header& base = header(0);
    const Header& h = header(group);
    const int baseBones = base.count(hdr::NumBones, hdr::BoneIndex, stride::Bone);
    const int bones = h.count(hdr::NumBones, hdr::BoneIndex, stride::Bone);
    Group& g = groups[static_cast<size_t>(group)];
    g.boneMap.assign(static_cast<size_t>(baseBones), 0);
    g.masterBone.assign(static_cast<size_t>(bones), 0);
    if (group == 0) {
        for (int j = 0; j < bones; ++j) g.boneMap[static_cast<size_t>(j)] = g.masterBone[static_cast<size_t>(j)] = j;
        return;
    }
    std::fill(g.boneMap.begin(), g.boneMap.end(), -1);
    for (int j = 0; j < bones; ++j) {
        const size_t bone = h.at(hdr::BoneIndex, j, stride::Bone);
        const char* name = h.entryText(bone, entry::BoneName);
        int k = 0;
        for (; k < baseBones; ++k) {
            const size_t baseBone = base.at(hdr::BoneIndex, k, stride::Bone);
            if (sameName(name, base.entryText(baseBone, entry::BoneName))) break;
        }
        if (k < baseBones) {
            g.masterBone[static_cast<size_t>(j)] = k;
            g.boneMap[static_cast<size_t>(k)] = j;
        } else {
            g.masterBone[static_cast<size_t>(j)] = -1;
        }
    }
}

void ReferenceModel::Merge::appendAttachments(int group) {
    const Header& h = header(group);
    Header& base = groups[0].header;
    const int localCount = h.count(hdr::NumLocalAttachments, hdr::LocalAttachmentIndex, stride::Attachment);
    const int numCheck = static_cast<int>(attachment.size());
    Group& g = groups[static_cast<size_t>(group)];
    g.masterAttachment.assign(static_cast<size_t>(localCount), 0);

    // The root's linear bone table, when it has one: attachment bone flags are mirrored into it.
    size_t linearBones = 0;
    if (const int32_t hdr2 = base.i32(hdr::Studiohdr2Index)) {
        const int32_t index = base.i32(static_cast<size_t>(hdr2) + entry::Hdr2LinearBoneIndex);
        if (index) linearBones = static_cast<size_t>(hdr2) + static_cast<size_t>(index);
    }

    for (int j = 0; j < localCount; ++j) {
        const size_t att = h.at(hdr::LocalAttachmentIndex, j, stride::Attachment);
        const int32_t localBone = h.i32(att + entry::AttachmentLocalBone);
        int n = localBone >= 0 && static_cast<size_t>(localBone) < g.masterBone.size() ? g.masterBone[static_cast<size_t>(localBone)] : -1;
        if (n == -1) continue;   // the attachment's bone does not exist in the root model
        const char* name = h.entryText(att, entry::AttachmentName);
        int k = 0;
        for (; k < numCheck; ++k) {
            const Header& other = header(attachment[static_cast<size_t>(k)].group);
            const size_t otherAtt = other.at(hdr::LocalAttachmentIndex, attachment[static_cast<size_t>(k)].index, stride::Attachment);
            if (sameName(name, other.entryText(otherAtt, entry::AttachmentName))) break;
        }
        if (k == numCheck) {
            k = static_cast<int>(attachment.size());
            attachment.push_back({group, j});
            // Make sure the bone flags are set so the attachment calculates. As in the SDK, the attachment
            // that sets them does not get its master index.
            const size_t bone = base.at(hdr::BoneIndex, n, stride::Bone);
            if ((base.u32(bone + entry::BoneFlags) & kBoneUsedByAttachment) == 0) {
                // The parent chain comes from disk: it is followed at most once per bone, so a loop in it ends.
                const int baseBones = base.count(hdr::NumBones, hdr::BoneIndex, stride::Bone);
                for (int steps = 0; n >= 0 && steps < baseBones; ++steps) {
                    const size_t current = base.at(hdr::BoneIndex, n, stride::Bone);
                    base.setU32(current + entry::BoneFlags, base.u32(current + entry::BoneFlags) | kBoneUsedByAttachment);
                    if (linearBones) {
                        const size_t flags = linearBones + static_cast<size_t>(base.i32(linearBones + entry::LinearBoneFlagsIndex)) + 4u * static_cast<size_t>(n);
                        base.setU32(flags, base.u32(flags) | kBoneUsedByAttachment);
                    }
                    n = base.i32(current + entry::BoneParent);
                }
                continue;
            }
        }
        g.masterAttachment[static_cast<size_t>(j)] = k;
    }
}

void ReferenceModel::Merge::appendPoseParameters(int group) {
    Header& h = groups[static_cast<size_t>(group)].header;
    const int localCount = h.count(hdr::NumLocalPoseParams, hdr::LocalPoseParamIndex, stride::PoseParam);
    const int numCheck = static_cast<int>(pose.size());
    std::vector<int32_t>& master = masters(group, &Group::masterPose);
    master.assign(static_cast<size_t>(localCount), 0);
    for (int j = 0; j < localCount; ++j) {
        const size_t param = h.at(hdr::LocalPoseParamIndex, j, stride::PoseParam);
        const char* name = h.entryText(param, entry::PoseName);
        int k = 0;
        for (; k < numCheck; ++k) {
            const Header& other = header(pose[static_cast<size_t>(k)].group);
            const size_t otherParam = other.at(hdr::LocalPoseParamIndex, pose[static_cast<size_t>(k)].index, stride::PoseParam);
            if (sameName(name, other.entryText(otherParam, entry::PoseName))) break;
        }
        if (k == numCheck) {
            k = static_cast<int>(pose.size());
            pose.push_back({group, j});
        } else {
            // A duplicate: widen the first declaration's range to cover both.
            Header& owner = groups[static_cast<size_t>(pose[static_cast<size_t>(k)].group)].header;
            const size_t ownerParam = owner.at(hdr::LocalPoseParamIndex, pose[static_cast<size_t>(k)].index, stride::PoseParam);
            const float start = std::min({owner.f32(ownerParam + entry::PoseEnd), h.f32(param + entry::PoseEnd), owner.f32(ownerParam + entry::PoseStart),
                                          h.f32(param + entry::PoseStart)});
            const float end = std::max({owner.f32(ownerParam + entry::PoseEnd), h.f32(param + entry::PoseEnd), owner.f32(ownerParam + entry::PoseStart),
                                        h.f32(param + entry::PoseStart)});
            owner.setF32(ownerParam + entry::PoseStart, start);
            owner.setF32(ownerParam + entry::PoseEnd, end);
        }
        master[static_cast<size_t>(j)] = k;
    }
}

void ReferenceModel::Merge::appendNodes(int group) {
    const Header& h = header(group);
    const int localCount = h.count(hdr::NumLocalNodes, hdr::LocalNodeNameIndex, sizeof(int32_t));
    const int numCheck = static_cast<int>(node.size());
    const auto nodeName = [](const Header& header, int index) {
        return header.text(header.i32(static_cast<size_t>(header.i32(hdr::LocalNodeNameIndex)) + 4u * static_cast<size_t>(index)));
    };
    std::vector<int32_t>& master = masters(group, &Group::masterNode);
    master.assign(static_cast<size_t>(localCount), 0);
    for (int j = 0; j < localCount; ++j) {
        const char* name = nodeName(h, j);
        int k = 0;
        for (; k < numCheck; ++k)
            if (sameName(name, nodeName(header(node[static_cast<size_t>(k)].group), node[static_cast<size_t>(k)].index))) break;
        if (k == numCheck) {
            k = static_cast<int>(node.size());
            node.push_back({group, j});
        }
        master[static_cast<size_t>(j)] = k;
    }
}

void ReferenceModel::Merge::appendIkLocks(int group) {
    Header& h = groups[static_cast<size_t>(group)].header;
    const int localCount = h.count(hdr::NumIkAutoplayLocks, hdr::IkAutoplayLockIndex, stride::IkAutoplayLock);
    const int numCheck = static_cast<int>(ikLock.size());
    for (int j = 0; j < localCount; ++j) {
        const int32_t chain = h.i32(h.at(hdr::IkAutoplayLockIndex, j, stride::IkAutoplayLock) + entry::IkLockChain);
        int k = 0;
        for (; k < numCheck; ++k) {
            const Header& other = header(ikLock[static_cast<size_t>(k)].group);
            if (other.i32(other.at(hdr::IkAutoplayLockIndex, ikLock[static_cast<size_t>(k)].index, stride::IkAutoplayLock) + entry::IkLockChain) == chain) break;
        }
        if (k == numCheck) ikLock.push_back({group, j});
    }
    if (group == 0) return;

    // Copy the knee directions the root leaves unset from the included model.
    Header& base = groups[0].header;
    const int chains = base.count(hdr::NumIkChains, hdr::IkChainIndex, stride::IkChain);
    if (chains != h.count(hdr::NumIkChains, hdr::IkChainIndex, stride::IkChain)) return;
    const auto kneeDir = [](const Header& header, int chain) -> size_t {
        const size_t chainEntry = header.at(hdr::IkChainIndex, chain, stride::IkChain);
        return chainEntry + static_cast<size_t>(header.i32(chainEntry + entry::IkChainLinkIndex)) + entry::IkLinkKneeDir;
    };
    const auto lengthSquared = [](const Header& header, size_t at) {
        const float x = header.f32(at), y = header.f32(at + 4), z = header.f32(at + 8);
        return x * x + y * y + z * z;
    };
    for (int j = 0; j < chains; ++j) {
        if (base.i32(base.at(hdr::IkChainIndex, j, stride::IkChain) + 8) <= 0) continue;   // no links
        const size_t baseKnee = kneeDir(base, j), knee = kneeDir(h, j);
        if (lengthSquared(base, baseKnee) == 0.0f && lengthSquared(h, knee) > 0.0f)
            for (size_t c = 0; c < 12; c += 4) base.setU32(baseKnee + c, h.u32(knee + c));
    }
}

void ReferenceModel::Merge::appendModels(int group) {
    appendSequences(group);
    appendAnimations(group);
    appendBoneMap(group);
    appendAttachments(group);
    appendPoseParameters(group);
    appendNodes(group);
    appendIkLocks(group);

    // Resolve every include of this header first (each resolution takes a reference), then merge them in order.
    std::vector<IncludedModel> valid;
    const Header h = header(group);
    for (int j = 0; j < h.count(hdr::NumIncludeModels, hdr::IncludeModelIndex, stride::IncludeModel); ++j) {
        const size_t include = h.at(hdr::IncludeModelIndex, j, stride::IncludeModel);
        const IncludedModel resolved = (*resolve)(h.entryText(include, entry::IncludeModelName));
        if (resolved.header == nullptr) continue;
        if (static_cast<int>(valid.size()) >= kMaxIncludesPerModel) break;
        valid.push_back(resolved);
    }
    for (const IncludedModel& include : valid) {
        // A model that includes itself, directly or through its includes, would be merged without end (the SDK
        // recurses until the stack is gone). Its reference stays taken: the models of such a ring are not unloaded by Release.
        if (std::find(mergePath.begin(), mergePath.end(), include.handle) != mergePath.end()) continue;
        const int child = static_cast<int>(groups.size());
        groups.emplace_back();
        groups.back().handle = include.handle;
        groups.back().header = Header(include.header, include.headerSize);
        includeHandles.push_back(include.handle);
        mergePath.push_back(include.handle);
        appendModels(child);
        mergePath.pop_back();
    }
}

namespace {

// Copies a vector of plain elements into storage the image points to.
template <class T>
void storeVector(std::vector<std::unique_ptr<uint8_t[]>>& storage, uint8_t* vectorAt, const std::vector<T>& elements) {
    UtlVectorImage image = {};
    if (!elements.empty()) {
        storage.push_back(std::make_unique<uint8_t[]>(elements.size() * sizeof(T)));
        std::memcpy(storage.back().get(), elements.data(), elements.size() * sizeof(T));
        image.elements = image.elementsCopy = storage.back().get();
    }
    image.allocationCount = image.size = static_cast<int>(elements.size());
    std::memcpy(vectorAt, &image, sizeof image);
}

}   // namespace

std::unique_ptr<ReferenceModel> ReferenceModel::build(MdlHandle rootHandle, uint8_t* rootHeader, size_t rootSize, const IncludeResolver& resolve) {
    std::unique_ptr<ReferenceModel> model(new ReferenceModel());
    Merge merge;
    merge.resolve = &resolve;
    merge.groups.emplace_back();
    merge.groups[0].handle = rootHandle;
    merge.groups[0].header = Header(rootHeader, rootSize);
    merge.mergePath.push_back(rootHandle);
    merge.appendModels(0);

    // The autoplay list is the one of the whole merged model: the merged sequences with the flag, by merged index.
    for (size_t i = 0; i < merge.seq.size(); ++i)
        if (merge.seqFlags(merge.seq[i].group, merge.seq[i].index) & kSeqAutoplay) model->autoplay_.push_back(static_cast<uint16_t>(i));

    uint8_t* image = model->image_;
    storeVector(model->storage_, image + virtualmodel::Sequences, merge.seq);
    storeVector(model->storage_, image + virtualmodel::Anims, merge.anim);
    storeVector(model->storage_, image + virtualmodel::Attachments, merge.attachment);
    storeVector(model->storage_, image + virtualmodel::Poses, merge.pose);
    storeVector(model->storage_, image + virtualmodel::Nodes, merge.node);
    storeVector(model->storage_, image + virtualmodel::IkLocks, merge.ikLock);
    storeVector(model->storage_, image + virtualmodel::AutoplaySequences, model->autoplay_);

    // virtualgroup_t: the cache slot (the handle as a pointer value), then boneMap, masterBone, masterSeq,
    // masterAnim, masterAttachment, masterPose, masterNode.
    const size_t groupCount = merge.groups.size();
    model->storage_.push_back(std::make_unique<uint8_t[]>(groupCount * virtualmodel::GroupStride));
    uint8_t* groupArray = model->storage_.back().get();
    std::memset(groupArray, 0, groupCount * virtualmodel::GroupStride);
    for (size_t i = 0; i < groupCount; ++i) {
        const Group& group = merge.groups[i];
        uint8_t* at = groupArray + i * virtualmodel::GroupStride;
        const uint64_t cache = group.handle;
        std::memcpy(at, &cache, sizeof cache);
        storeVector(model->storage_, at + 8 + 0 * virtualmodel::VectorSize, group.boneMap);
        storeVector(model->storage_, at + 8 + 1 * virtualmodel::VectorSize, group.masterBone);
        storeVector(model->storage_, at + 8 + 2 * virtualmodel::VectorSize, group.masterSeq);
        storeVector(model->storage_, at + 8 + 3 * virtualmodel::VectorSize, group.masterAnim);
        storeVector(model->storage_, at + 8 + 4 * virtualmodel::VectorSize, group.masterAttachment);
        storeVector(model->storage_, at + 8 + 5 * virtualmodel::VectorSize, group.masterPose);
        storeVector(model->storage_, at + 8 + 6 * virtualmodel::VectorSize, group.masterNode);
    }
    UtlVectorImage groups = {};
    groups.elements = groups.elementsCopy = groupArray;
    groups.allocationCount = groups.size = static_cast<int>(groupCount);
    std::memcpy(image + virtualmodel::Groups, &groups, sizeof groups);

    model->includes_ = std::move(merge.includeHandles);
    return model;
}

}   // namespace dctest::reference
