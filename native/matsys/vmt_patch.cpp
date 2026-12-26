// Patch expansion of .vmt files, following the stock engine (materialsystem.dll 2026-12: LoadVMTFile at
// 0x10210, the include loop at 0xCD60, the pair merge at 0x10380, the apply at 0xD130 and 0xFCC0).
#include "vmt.h"

#include <cstdio>
#include <utility>

namespace g64ms {

namespace {

constexpr int kMaxIncludes = 10;
constexpr std::string_view kDummyKey = "__vmtpatchdummy";

// The text GetString("include") gives: the value as is, a number formatted as the stock engine does, empty for
// a section.
std::string includeText(const VmtNode& node) {
    char buffer[32];
    switch (node.type) {
        case VmtType::String: return std::string(node.text);
        case VmtType::Int: std::snprintf(buffer, sizeof(buffer), "%d", node.intValue); return buffer;
        case VmtType::Float: std::snprintf(buffer, sizeof(buffer), "%f", static_cast<double>(node.floatValue)); return buffer;
        default: return {};
    }
}

bool isScalar(VmtType type) { return type == VmtType::String || type == VmtType::Int || type == VmtType::Float; }

void setScalar(VmtDoc& destination, uint32_t parent, const VmtNode& source) {
    switch (source.type) {
        case VmtType::String: destination.setString(parent, source.key, source.text); break;
        case VmtType::Int: destination.setInt(parent, source.key, source.intValue); break;
        case VmtType::Float: destination.setFloat(parent, source.key, source.floatValue); break;
        default: break;   // the stock switch has no case for uint64 values
    }
}

// Merging one level's insert or replace section into the pair collected so far: scalar keys are set (later
// levels over earlier ones), then each section is merged into the section of the same name, created if missing.
void mergeLevel(const VmtDoc& source, uint32_t sourceSection, VmtDoc& destination, uint32_t destinationSection) {
    for (uint32_t child = source.firstChild(sourceSection); child != VmtDoc::kNone; child = source.next(child)) {
        if (isScalar(source.node(child).type)) setScalar(destination, destinationSection, source.node(child));
    }
    for (uint32_t child = source.firstChild(sourceSection); child != VmtDoc::kNone; child = source.next(child)) {
        if (source.node(child).type != VmtType::Section) continue;
        const uint32_t target = destination.findKey(destinationSection, source.node(child).key, true);
        mergeLevel(source, child, destination, target);
    }
}

// Applying the collected insert (replaceOnly false) or replace (true) to the final material.
void applyPatch(VmtDoc& destination, uint32_t destinationSection, const VmtDoc& source, uint32_t sourceSection,
                bool replaceOnly, bool createdByPatch) {
    for (uint32_t child = source.firstChild(sourceSection); child != VmtDoc::kNone; child = source.next(child)) {
        const VmtNode& node = source.node(child);
        if (replaceOnly && destination.find(destinationSection, node.key) == VmtDoc::kNone) continue;
        if (node.type == VmtType::Section) {
            const uint32_t target = destination.findKey(destinationSection, node.key, true);
            applyPatch(destination, target, source, child, replaceOnly, true);
        } else {
            setScalar(destination, destinationSection, node);
        }
    }
    // A section the patch created and left empty gets a marker key so that it does not vanish.
    if (createdByPatch && destination.firstChild(destinationSection) == VmtDoc::kNone) {
        destination.setInt(destinationSection, kDummyKey, 1);
    }
    if (!replaceOnly) return;
    for (uint32_t child = destination.firstChild(destinationSection); child != VmtDoc::kNone; child = destination.next(child)) {
        const uint32_t counterpart = source.find(sourceSection, destination.node(child).key);
        if (counterpart != VmtDoc::kNone && source.node(counterpart).type == VmtType::Section) {
            applyPatch(destination, child, source, counterpart, replaceOnly, false);
        }
    }
}

bool isPatch(const VmtDoc& doc) {
    return doc.root() != VmtDoc::kNone && VmtDoc::equalsIgnoreCase(doc.node(doc.root()).key, "patch");
}

VmtParseOptions named(VmtParseOptions options, std::string_view fileName) {
    options.fileName = fileName;
    return options;
}

// The stock "vmt_patches" object: one insert and one replace section.
struct CollectedPatch {
    VmtDoc doc;
    uint32_t root = doc.findKey(VmtDoc::kNone, "vmt_patches", true);
    uint32_t insert = doc.findKey(root, "insert", true);
    uint32_t replace = doc.findKey(root, "replace", true);

    void applyTo(VmtDoc& target) const {
        if (target.root() == VmtDoc::kNone) return;
        applyPatch(target, target.root(), doc, insert, false, false);
        applyPatch(target, target.root(), doc, replace, true, false);
    }
};

// Follows the includes of the patch file `*current` and collects what each level changes; `*current` is the last file read. False when an
// include cannot be read.
bool collectPatch(VmtFileSource& files, const VmtParseOptions& options, VmtDoc** current, VmtDoc (&loaded)[2], CollectedPatch& patch, VmtLoadResult& result) {
    int next = 0;
    int includeCount = 0;
    std::vector<char> bytes;
    while (includeCount < kMaxIncludes && isPatch(**current)) {
        const VmtDoc& file = **current;
        const uint32_t level = file.root();
        const uint32_t insert = file.find(level, "insert");
        if (insert != VmtDoc::kNone) mergeLevel(file, insert, patch.doc, patch.insert);
        const uint32_t replace = file.find(level, "replace");
        if (replace != VmtDoc::kNone) mergeLevel(file, replace, patch.doc, patch.replace);

        const uint32_t includeNode = file.find(level, "include");
        const std::string include = includeNode == VmtDoc::kNone ? std::string() : includeText(file.node(includeNode));
        if (!IsValidIncludePath(include)) break;

        if (!files.read(include, bytes)) return false;
        loaded[next].parseOwned(std::move(bytes), named(options, include));
        result.errorCount += loaded[next].errorCount();
        *current = &loaded[next];
        next ^= 1;
        result.includes.push_back(include);
        ++includeCount;
        ++result.patchLevels;
    }
    result.hitPatchLimit = includeCount >= kMaxIncludes;
    return true;
}

}   // namespace

bool IsValidIncludePath(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.front() == '\\') return false;
    if (path.find("\\\\") != std::string_view::npos || path.find("..") != std::string_view::npos) return false;
    return path.find_first_of(":\r\n\t?|><\"") == std::string_view::npos;
}

std::string VmtPathOf(std::string_view name, bool uncName) {
    return uncName ? std::string(name) + ".vmt" : "materials/" + std::string(name) + ".vmt";
}

void LoadVmt(VmtFileSource& files, std::string_view name, bool uncName, const VmtParseOptions& options,
             VmtLoadResult& result) {
    result.status = VmtLoadStatus::Ok;
    result.includes.clear();
    result.patchLevels = 0;
    result.hitPatchLimit = false;
    result.errorCount = 0;

    const std::string path = VmtPathOf(name, uncName);
    std::vector<char> bytes;
    if (!files.read(path, bytes)) {
        result.status = VmtLoadStatus::FileNotFound;
        result.vmt.clear();
        return;
    }
    VmtDoc original;
    original.parseOwned(std::move(bytes), named(options, path));
    result.errorCount = original.errorCount();

    VmtDoc loaded[2];   // the include being read and the one before it; they outlive the patch block
    VmtDoc* current = &original;
    if (isPatch(original)) {
        CollectedPatch patch;
        if (!collectPatch(files, options, &current, loaded, patch, result)) {
            result.status = VmtLoadStatus::IncludeFailed;
            result.vmt = std::move(original);
            return;
        }
        patch.applyTo(*current);
    }
    result.vmt = std::move(*current);
}

void OverlayPatchFile(VmtFileSource& files, std::string_view name, bool uncName, const VmtParseOptions& options, VmtDoc& target) {
    std::vector<char> bytes;
    const std::string path = VmtPathOf(name, uncName);
    if (!files.read(path, bytes)) return;
    VmtDoc file, loaded[2];
    file.parseOwned(std::move(bytes), named(options, path));
    if (!isPatch(file)) return;
    VmtDoc* current = &file;
    CollectedPatch patch;
    VmtLoadResult read;
    if (collectPatch(files, options, &current, loaded, patch, read)) patch.applyTo(target);
}

}   // namespace g64ms
