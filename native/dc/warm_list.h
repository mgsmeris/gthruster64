// The warm list (docs/datacache-rewrite.md phase 5): the models a map load asked for, kept per map so the next load
// of that map can start reading them before the engine asks. A list only changes timing; a stale or damaged one
// costs reads of models the map no longer uses.
//
// One text file per map in the list directory ("G64MODELUSE 1", then one model name per line, in the order the engine
// asked). The newest kMaxLists files are kept, as the file read-ahead keeps its lists.
#pragma once
#include <string>
#include <unordered_set>
#include <vector>

namespace g64dc {

class WarmList {
public:
    static constexpr size_t kMaxLists = 20;
    static constexpr size_t kMaxModels = 20000;

    void setDirectory(std::string directory) { directory_ = std::move(directory); }
    const std::string& directory() const { return directory_; }
    void setMapName(const std::string& name);
    bool hasMap() const { return !map_.empty(); }

    // The recorded list of the current map: empty when the map is unknown, has no list or the list is unreadable.
    std::vector<std::string> read() const;

    // Starts a recording for the current map; note() adds each distinct name in the order it is first asked for.
    void beginRecording();
    void note(const std::string& name);
    // Writes the list when it has names, then prunes old lists. False when nothing was written.
    bool endRecording();
    size_t recorded() const { return recording_.size(); }

private:
    std::string prefix() const;   // the directory with a trailing separator
    std::string pathOf(const std::string& map) const;
    void prune() const;

    std::string directory_;
    std::string map_;
    bool recordingNow_ = false;
    std::vector<std::string> recording_;
    std::unordered_set<std::string> seen_;
};

}   // namespace g64dc
