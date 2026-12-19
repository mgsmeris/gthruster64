#include "warm_list.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <utility>

namespace g64dc {
namespace {

constexpr const char* kHeaderLine = "G64MODELUSE 1";
constexpr const char* kExtension = ".gmu";
constexpr size_t kMaxNameLength = 260;

// A map name as a file name: lower case, only letters, digits and "_-.".
std::string fileSafe(const std::string& map) {
    std::string safe;
    for (char c : map) {
        const unsigned char u = static_cast<unsigned char>(c);
        safe.push_back(std::isalnum(u) || c == '_' || c == '-' || c == '.' ? static_cast<char>(std::tolower(u)) : '_');
    }
    return safe;
}

}   // namespace

void WarmList::setMapName(const std::string& name) { map_ = fileSafe(name); }

std::string WarmList::prefix() const {
    std::string path = directory_;
    if (!path.empty() && path.back() != '\\' && path.back() != '/') path.push_back('\\');
    return path;
}

std::string WarmList::pathOf(const std::string& map) const { return prefix() + map + kExtension; }

std::vector<std::string> WarmList::read() const {
    std::vector<std::string> names;
    if (map_.empty() || directory_.empty()) return names;
    std::ifstream file(pathOf(map_));
    std::string line;
    if (!file || !std::getline(file, line) || line != kHeaderLine) return names;
    while (names.size() < kMaxModels && std::getline(file, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (!line.empty() && line.size() <= kMaxNameLength) names.push_back(line);
    }
    return names;
}

void WarmList::beginRecording() {
    recording_.clear();
    seen_.clear();
    recordingNow_ = true;
}

void WarmList::note(const std::string& name) {
    if (!recordingNow_ || recording_.size() >= kMaxModels || name.empty() || name.size() > kMaxNameLength) return;
    if (seen_.insert(name).second) recording_.push_back(name);
}

bool WarmList::endRecording() {
    recordingNow_ = false;
    if (map_.empty() || directory_.empty() || recording_.empty()) return false;
    CreateDirectoryA(directory_.c_str(), nullptr);
    {
        std::ofstream file(pathOf(map_), std::ios::trunc);
        file << kHeaderLine << '\n';
        for (const std::string& name : recording_) file << name << '\n';
        if (!file) return false;
    }
    prune();
    return true;
}

// Keeps the newest lists.
void WarmList::prune() const {
    struct Found {
        std::string path;
        FILETIME written;
    };
    std::vector<Found> found;
    WIN32_FIND_DATAA data;
    const std::string pattern = prefix() + "*" + kExtension;
    HANDLE search = FindFirstFileA(pattern.c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        found.push_back({prefix() + data.cFileName, data.ftLastWriteTime});
    } while (FindNextFileA(search, &data));
    FindClose(search);
    if (found.size() <= kMaxLists) return;
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return CompareFileTime(&a.written, &b.written) > 0; });
    for (size_t i = kMaxLists; i < found.size(); ++i) DeleteFileA(found[i].path.c_str());
}

}   // namespace g64dc
