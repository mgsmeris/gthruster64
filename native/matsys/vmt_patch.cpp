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

    const std::string path = VmtPathOf(name, uncName);
    std::vector<char> bytes;
    if (!files.read(path, bytes)) {
        result.status = VmtLoadStatus::FileNotFound;
        result.vmt.clear();
        return;
    }
    VmtDoc original;
    original.parseOwned(std::move(bytes), named(options, path));

    VmtDoc loaded[2];   // the include being read and the one before it; they outlive the patch block
    VmtDoc* current = &original;
    if (isPatch(original)) {
        VmtDoc collected;   // the stock "vmt_patches" object: one insert and one replace section
        const uint32_t collectedRoot = collected.findKey(VmtDoc::kNone, "vmt_patches", true);
        const uint32_t collectedInsert = collected.findKey(collectedRoot, "insert", true);
        const uint32_t collectedReplace = collected.findKey(collectedRoot, "replace", true);

        int next = 0;
        int includeCount = 0;
        while (includeCount < kMaxIncludes && isPatch(*current)) {
            const uint32_t level = current->root();
            const uint32_t insert = current->find(level, "insert");
            if (insert != VmtDoc::kNone) mergeLevel(*current, insert, collected, collectedInsert);
            const uint32_t replace = current->find(level, "replace");
            if (replace != VmtDoc::kNone) mergeLevel(*current, replace, collected, collectedReplace);

            const uint32_t includeNode = current->find(level, "include");
            const std::string include = includeNode == VmtDoc::kNone ? std::string() : includeText(current->node(includeNode));
            if (!IsValidIncludePath(include)) break;

            if (!files.read(include, bytes)) {
                result.status = VmtLoadStatus::IncludeFailed;
                result.vmt = std::move(original);
                return;
            }
            loaded[next].parseOwned(std::move(bytes), named(options, include));
            current = &loaded[next];
            next ^= 1;
            result.includes.push_back(include);
            ++includeCount;
            ++result.patchLevels;
        }
        result.hitPatchLimit = includeCount >= kMaxIncludes;

        if (current->root() != VmtDoc::kNone) {
            const uint32_t finalRoot = current->root();
            applyPatch(*current, finalRoot, collected, collectedInsert, false, false);
            applyPatch(*current, finalRoot, collected, collectedReplace, true, false);
        }
    }
    result.vmt = std::move(*current);
}

}   // namespace g64ms
