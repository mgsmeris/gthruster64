#include "path.h"

#include <cctype>

namespace g64fs {
namespace {

char lowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

}   // namespace

std::string toLowerAscii(std::string_view text) {
    std::string lowered(text);
    makeLowerAscii(lowered);
    return lowered;
}

void makeLowerAscii(std::string& text) {
    for (char& c : text) c = lowerAscii(c);
}

bool isAbsolutePath(std::string_view name) {
    return name.size() >= 2 && name[1] == ':' && std::isalpha(static_cast<unsigned char>(name[0])) != 0;
}

bool isRootedPath(std::string_view name) { return isAbsolutePath(name) || (name.size() > 1 && isSlash(name[0])); }

bool hasDotComponent(std::string_view name) {
    for (size_t dot = name.find('.'); dot != std::string_view::npos; dot = name.find('.', dot + 1))
        if ((dot == 0 || isSlash(name[dot - 1])) && (dot + 1 == name.size() || isSlash(name[dot + 1]))) return true;
    return false;
}

void normalizeRelativeName(std::string_view name, std::string& out) {
    out.clear();
    out.reserve(name.size());
    size_t componentStart = 0;   // start of the current component in `out`
    for (size_t i = 0; i <= name.size(); ++i) {
        const bool atEnd = i == name.size();
        const char c = atEnd ? '/' : (name[i] == '\\' ? '/' : name[i]);
        if (c != '/') {
            out.push_back(c);
            continue;
        }
        const std::string_view component(out.data() + componentStart, out.size() - componentStart);
        if (component.empty() || component == ".") {
            out.resize(componentStart);
        } else if (!atEnd) {
            out.push_back('/');
            componentStart = out.size();
        }
    }
    while (!out.empty() && out.back() == '/') out.pop_back();
}

std::string toOsSeparators(std::string_view path) {
    std::string converted(path);
    for (char& c : converted)
        if (c == '/') c = '\\';
    while (!converted.empty() && converted.back() == '\\') converted.pop_back();
    return converted;
}

std::string osSpelling(std::string_view name) {
    std::string spelled;
    spelled.reserve(name.size());
    for (const char c : name) {
        if (!isSlash(c)) spelled.push_back(c);
        else if (spelled.empty() || spelled.back() != '\\') spelled.push_back('\\');
    }
    return spelled;
}

std::string joinRelative(std::string_view dir, std::string_view name) {
    if (dir.empty()) return std::string(name);
    std::string joined(dir);
    joined.push_back('/');
    joined.append(name);
    return joined;
}

void splitDirectoryAndName(std::string_view path, std::string_view& dir, std::string_view& name) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string_view::npos) {
        dir = {};
        name = path;
    } else {
        dir = path.substr(0, slash);
        name = path.substr(slash + 1);
    }
}

std::string_view splitPathIdPrefix(std::string_view name, std::string& pathId, bool& hasPathId) {
    constexpr size_t kMaxPathIdLength = 259;
    pathId.clear();
    hasPathId = false;
    if (name.size() < 2 || name[0] != '/' || name[1] != '/') return name;
    size_t end = 2;
    while (end < name.size() && name[end] != '/' && name[end] != '\\' && end - 2 < kMaxPathIdLength) ++end;
    pathId.assign(name.substr(2, end - 2));
    hasPathId = pathId != "*";
    if (!hasPathId) pathId.clear();
    if (end < name.size()) ++end;
    return name.substr(end);
}

PathIdChoice choosePathId(std::string_view name, const char* pathId) {
    PathIdChoice choice;
    choice.callerId = pathId;
    choice.prefixed = name.size() >= 2 && name[0] == '/' && name[1] == '/';
    choice.name = splitPathIdPrefix(name, choice.prefixId, choice.named);
    return choice;
}

bool escapesDirectory(std::string_view relativeName) {
    size_t start = 0;
    while (start <= relativeName.size()) {
        size_t end = relativeName.find_first_of("/\\", start);
        if (end == std::string_view::npos) end = relativeName.size();
        if (relativeName.substr(start, end - start) == "..") return true;
        start = end + 1;
    }
    return false;
}

bool wildcardMatch(std::string_view pattern, std::string_view text) {
    size_t p = 0, t = 0;
    size_t starPattern = std::string_view::npos, starText = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            starPattern = p++;
            starText = t;
        } else if (p < pattern.size() && (pattern[p] == '?' || lowerAscii(pattern[p]) == lowerAscii(text[t]))) {
            ++p;
            ++t;
        } else if (starPattern != std::string_view::npos) {
            p = starPattern + 1;
            t = ++starText;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

bool vpkWildcardMatch(std::string_view pattern, std::string_view name, bool isDirectory) {
    const size_t dot = pattern.rfind('.');
    const std::string_view stem = pattern.substr(0, std::min(dot, pattern.find('*')));
    std::string_view extension = dot == std::string_view::npos ? std::string_view() : pattern.substr(dot + 1);
    extension = extension.substr(0, extension.find('*'));
    const auto startsWith = [](std::string_view text, std::string_view prefix) { return equalsNoCase(text.substr(0, prefix.size()), prefix); };
    if (!startsWith(name, stem)) return false;
    if (extension.empty()) return true;
    const size_t nameDot = name.rfind('.');
    return !isDirectory && nameDot != std::string_view::npos && startsWith(name.substr(nameDot + 1), extension);
}

bool equalsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lowerAscii(a[i]) != lowerAscii(b[i])) return false;
    return true;
}

bool endsWithNoCase(std::string_view text, std::string_view suffix) {
    return suffix.size() <= text.size() && equalsNoCase(text.substr(text.size() - suffix.size()), suffix);
}

}   // namespace g64fs
