// .vmt files: our own parser and the patch expansion of the stock engine.
//
// A .vmt is the KeyValues text format. The parser reproduces what the stock engine's KeyValues::LoadFromBuffer
// produces for it (token rules, comments, [$PLATFORM] conditionals, duplicate keys kept, values classified as
// int / float / uint64 / string by the same strtol and strtod test) but into a flat array of nodes over the file
// bytes: no allocation per node, no symbol table, no lock. See docs/materialsystem-rewrite.md section 3.6.
#pragma once
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace g64ms {

enum class VmtType : uint8_t {
    Section,
    String,
    Int,
    Float,
    UInt64,
};

struct VmtNode {
    std::string_view key;
    std::string_view text;       // the value as written, for every type but Section
    union {
        int32_t intValue;
        float floatValue;
        uint64_t uint64Value;
    };
    uint32_t parent;
    uint32_t firstChild;
    uint32_t lastChild;
    uint32_t next;
    VmtType type;
};

struct VmtParseOptions {
    // The stock loader creates its KeyValues without UsesEscapeSequences(true) (observed in
    // CMaterialSubRect::PrecacheVars; assumed the same for CMaterial), so backslashes in quoted text stay.
    bool escapeSequences = false;
    // Whose text it is: with a name the errors are printed as stock prints them, "KeyValues Error: ... in file <name>".
    std::string_view fileName;
    // False: errors are counted and not printed.
    bool printErrors = true;
};

class VmtDoc {
public:
    static constexpr uint32_t kNone = 0xFFFFFFFFu;

    // Parses `text`, which must stay alive and unchanged while the document is used. Never fails: a malformed
    // file leaves the nodes read so far and counts the problems, as the stock parser does (it only warns).
    void parse(std::string_view text, const VmtParseOptions& options = {});
    // Same, with the document keeping the bytes.
    void parseOwned(std::vector<char> bytes, const VmtParseOptions& options = {});
    void clear();

    // The first top-level section: the shader name and its parameters. kNone for an empty file.
    uint32_t root() const { return firstRoot_; }
    const VmtNode& node(uint32_t index) const { return nodes_[index]; }
    uint32_t firstChild(uint32_t parent) const { return nodes_[parent].firstChild; }
    uint32_t next(uint32_t index) const { return nodes_[index].next; }
    // First child of `parent` whose key equals `key` ignoring ASCII case; with kNone as parent, the roots.
    uint32_t find(uint32_t parent, std::string_view key) const;
    // Whether a key at any depth, of a section or a value, has `part` in it, ignoring ASCII case.
    bool anyKeyContains(std::string_view part) const;

    // Keys and values counted in the tree reachable from the roots (rejected conditionals excluded).
    size_t liveNodeCount() const;
    bool empty() const { return firstRoot_ == kNone; }

    uint32_t errorCount() const { return errorCount_; }
    std::string_view firstError() const { return firstError_; }
    // "#include" and "#base" lines are not followed (a .vmt does not use them); the count lets a test see one.
    uint32_t unsupportedDirectives() const { return unsupportedDirectives_; }

    // ---- editing, for the patch merge. Strings are copied into the document.
    // The child named `key` of `parent`, appended as an empty section when absent and `create` is set.
    uint32_t findKey(uint32_t parent, std::string_view key, bool create);
    void setString(uint32_t parent, std::string_view key, std::string_view value);
    void setInt(uint32_t parent, std::string_view key, int32_t value);
    void setFloat(uint32_t parent, std::string_view key, float value);

    // ---- building, for a document made from a KeyValues tree: every call appends one node, duplicate keys included, in the order
    // the tree has them. `parent` kNone appends a root. Strings are copied into the document.
    uint32_t appendSection(uint32_t parent, std::string_view key);
    void appendString(uint32_t parent, std::string_view key, std::string_view value);
    void appendInt(uint32_t parent, std::string_view key, int32_t value);
    void appendFloat(uint32_t parent, std::string_view key, float value);
    void appendUInt64(uint32_t parent, std::string_view key, uint64_t value);

    static bool equalsIgnoreCase(std::string_view a, std::string_view b);

private:
    friend class VmtParser;

    std::string_view keep(std::string_view text);
    uint32_t newNode(uint32_t parent, std::string_view key);
    uint32_t scalarSlot(uint32_t parent, std::string_view key);
    void unlinkLast(uint32_t parent, uint32_t node);

    std::vector<VmtNode> nodes_;
    std::vector<char> owned_;
    std::deque<std::string> strings_;   // processed or edited text; deque keeps the views valid
    uint32_t firstRoot_ = kNone;
    uint32_t lastRoot_ = kNone;
    uint32_t errorCount_ = 0;
    uint32_t unsupportedDirectives_ = 0;
    std::string firstError_;
};

// ---- loading a material's .vmt with patch expansion

// Where files come from. `path` is as the stock engine builds it ("materials/<name>.vmt", or an include key
// verbatim). Returns false when the file does not exist.
class VmtFileSource {
public:
    virtual ~VmtFileSource() = default;
    virtual bool read(std::string_view path, std::vector<char>& bytes) = 0;
    // Whether the file is there. The default reads it; a source that can ask its directories without reading answers faster.
    virtual bool exists(std::string_view path) {
        std::vector<char> bytes;
        return read(path, bytes);
    }
};

enum class VmtLoadStatus : uint8_t {
    Ok,
    FileNotFound,       // the stock LoadVMTFile returns false
    IncludeFailed,      // a patch whose include cannot be read: the patch file itself is the result (shader "patch")
};

struct VmtLoadResult {
    VmtLoadStatus status = VmtLoadStatus::Ok;
    VmtDoc vmt;                               // the final material: the base file with the patches applied
    std::vector<std::string> includes;        // include paths read, outermost first
    uint32_t patchLevels = 0;                 // how many "patch" files were expanded
    bool hitPatchLimit = false;               // 10 includes read: the stock "Infinite recursion in patch file?"
    uint32_t errorCount = 0;                  // parse errors in all the files read
};

// The stock "VMT patch include path" test (FUN_18006ad40 in the 2026-12 binary): non-empty, not rooted, and
// none of  \\  :  ..  CR LF TAB  ?  |  >  <  "
bool IsValidIncludePath(std::string_view path);

// The path LoadVmt reads for a material name: "materials/<name>.vmt", or "<name>.vmt" for a name that starts with "//" (a UNC path).
std::string VmtPathOf(std::string_view name, bool uncName);

// Reads "materials/<name>.vmt" and expands "patch" files the way the stock engine does: the insert and replace
// sections of every level are merged into one pair (inner levels over outer ones), up to 10 includes are
// followed, then the pair is applied to the final base file: insert sets every scalar key (creating sections as
// needed), replace sets only keys that already exist.
void LoadVmt(VmtFileSource& files, std::string_view name, bool uncName, const VmtParseOptions& options,
             VmtLoadResult& result);

// SetShaderAndParams' use of the file with the material's own name: when its root is "patch", what it inserts and replaces is laid over
// `target` (stock 0x11A80); what it includes is read for its own patches only.
void OverlayPatchFile(VmtFileSource& files, std::string_view name, bool uncName, const VmtParseOptions& options, VmtDoc& target);

}   // namespace g64ms
