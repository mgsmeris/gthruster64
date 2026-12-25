// Path and name helpers shared by the search paths, the VPK index and the open path.
#pragma once
#include <string>
#include <string_view>

namespace g64fs {

std::string toLowerAscii(std::string_view text);
void makeLowerAscii(std::string& text);

// True for a name that starts with a drive letter ("c:/...", "C:\...").
bool isAbsolutePath(std::string_view name);
// Also a name that starts with a slash and has more behind it: the stock DLL looks such a name up from the root of the current drive, not in the search paths.
bool isRootedPath(std::string_view name);
// Whether a component of the name is ".". A VPK of the stock DLL has no file or folder of such a name.
bool hasDotComponent(std::string_view name);
inline bool isSlash(char c) { return c == '/' || c == '\\'; }

// The key form of a name relative to a search path: forward slashes, no repeated or leading slashes,
// no trailing slash, no "./" components. ".." components are kept (the OS resolves them, as for the stock DLL); the case is kept.
void normalizeRelativeName(std::string_view name, std::string& out);

// A full path in the form the stock DLL returns: backslashes, no trailing slash.
std::string toOsSeparators(std::string_view path);

// The name with backslashes and no repeated ones; a slash at the end and "." components stay, as in the paths the stock DLL returns.
std::string osSpelling(std::string_view name);

// "dir/name" with one separator; an empty dir gives the name alone.
std::string joinRelative(std::string_view dir, std::string_view name);

// Splits "a/b/c.txt" into "a/b" and "c.txt". A name without a slash has an empty directory.
void splitDirectoryAndName(std::string_view path, std::string_view& dir, std::string_view& name);

// Case-insensitive match with '*' (any run) and '?' (any one character), as FindFirst wildcards use.
bool wildcardMatch(std::string_view pattern, std::string_view text);

// The stock DLL's match in a VPK: only the text before the first '*' counts, and the extension's before its own '*' (a prefix too).
// With an extension only files match.
bool vpkWildcardMatch(std::string_view pattern, std::string_view name, bool isDirectory);

// A name may start with "//pathid/", which names the path ID and replaces the one the caller passed. "*" names no path ID.
// Returns the rest of the name; `pathId` receives the ID (empty when the name has no prefix or names "*"), and `hasPathId` is
// true when the prefix named one.
std::string_view splitPathIdPrefix(std::string_view name, std::string& pathId, bool& hasPathId);

// The name and the path ID a call works with: a "//id/" prefix of the name wins over the ID the caller passed, as it does in
// every call of the stock DLL that walks the search paths or opens a file.
struct PathIdChoice {
    std::string_view name;     // without the prefix; a view into the name given
    std::string prefixId;
    const char* callerId = nullptr;
    bool prefixed = false;     // the name began with "//"
    bool named = false;        // and the prefix named an ID, not "*"

    const char* pathId() const { return prefixed ? (named ? prefixId.c_str() : nullptr) : callerId; }
};
PathIdChoice choosePathId(std::string_view name, const char* pathId);

// True when a relative name has a ".." component, which would step out of the directory it is joined to.
bool escapesDirectory(std::string_view relativeName);

bool equalsNoCase(std::string_view a, std::string_view b);
bool endsWithNoCase(std::string_view text, std::string_view suffix);

}   // namespace g64fs
