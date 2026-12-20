// Mounting an addon file: slot 2 (stock 4CC30) for a path the caller names, and 4BBB0 for a subscription of the workshop list.
// Both parse the GMA the way the stock DLL does (gma.cpp, with the whitelist of whitelist.cpp), serve its files as a pack search path
// and record which addon serves which file name, so that a Lua file two workshop addons both contain is reported.
#include "addon_state.h"

#include "game_interface.h"
#include "gma.h"
#include "path.h"
#include "whitelist.h"

#include <cstdlib>
#include <string_view>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}
__declspec(dllimport) void DevWarning(const char* format, ...);

namespace g64fs {
namespace {

constexpr const char* kModPathId = "MOD";
constexpr const char* kWorkshopPathId = "workshop";
constexpr std::string_view kFontCacheFolder = "cache/workshop/";
constexpr std::string_view kGamemodesPrefix = "gamemodes/";
constexpr std::string_view kGamemodeContent = "/content/";
constexpr std::string_view kWorkshopContentPrefix = "content/4000/";   // a relative path that names a workshop item
constexpr std::string_view kOutdatedSuffix = ".outdated";
constexpr std::string_view kLuaSuffix = ".lua";
constexpr std::string_view kModelSuffix = ".mdl";
constexpr int kMountModeIgnoreMounted = 1;
constexpr int kMountModeServerDownload = 2;
constexpr int kScriptHostNotifySlot = 8;
constexpr int kNotifyMissingFile = 2;
constexpr int kLuaConflictCallbackSlot = 10;   // of the object that slot 10 of the Addon object was given

bool startsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

template <class Result, class... Arguments>
Result callAddonSlot(AddonObject* self, int slot, Arguments... arguments) {
    return reinterpret_cast<Result (*)(AddonObject*, Arguments...)>(self->vtable[slot])(self, arguments...);
}

// Slot 16: the file of a workshop item, found in its folder. The slot fills `result` the way a function returning a string does.
std::string resolveWorkshopFile(AddonObject* self, uint64_t workshopId, bool flag) {
    std::string result;
    callAddonSlot<void>(self, addon_call::ResolveWorkshopFile, &result, workshopId, static_cast<uint64_t>(flag));
    return result;
}

// A relative "content/4000/<id>/..." path names the workshop item, whose file slot 16 finds. Other paths are mounted as given.
void resolveWorkshopPath(AddonObject* self, std::string& path, uint64_t& workshopId) {
    const size_t idEnd = path.find('/', kWorkshopContentPrefix.size());
    if (idEnd == std::string::npos || idEnd <= kWorkshopContentPrefix.size()) return;
    const uint64_t id = std::strtoull(path.substr(kWorkshopContentPrefix.size(), idEnd - kWorkshopContentPrefix.size()).c_str(), nullptr, 10);
    if (id == 0) return;
    path = resolveWorkshopFile(self, id, false);
    if (workshopId == 0) workshopId = id;
}

// Where a path the addon layer was given is on disk: the first search path of MOD, then GAME, that holds it as a loose file.
bool locateOnDisk(FileSystem& files, const std::string& path, std::string& osPath) {
    Location location;
    for (const char* pathId : {kModPathId, static_cast<const char*>(nullptr)})
        if (files.locateFile(path, pathId, kFilterNone, location) && !location.isPackFile() && !location.osPath.empty()) {
            osPath = location.osPath;
            return true;
        }
    return false;
}

// The pack of the addon at `path`, parsed the way the stock DLL does. Logs every reason it is refused, like the stock DLL.
std::shared_ptr<GmaArchive> parseAddonFile(FileSystem& files, const std::string& path, uint64_t creationTime, std::string& osPath) {
    if (!locateOnDisk(files, path, osPath)) {
        Warning("Not loading addon '%s' - file doesn't exist\n", path.c_str());
        return nullptr;
    }
    std::string error;
    std::shared_ptr<GmaArchive> pack = GmaArchive::mount(osPath, error, GmaMountOptions{true, creationTime});
    if (!pack && !error.empty()) Warning("%s\n", error.c_str());
    return pack;
}

bool canOpenForReading(FileSystem& files, const std::string& path) {
    return files.open(path.c_str(), "rb", kModPathId) != nullptr || files.open(path.c_str(), "rb", nullptr) != nullptr;
}

// Serves the pack ahead of everything else of GAME and takes over the names of its files in the index. The same addon mounted
// before goes first, with its names.
template <class ReportConflict>
void serve(AddonState& state, const MountedAddon& addon, MountResult* result, ReportConflict&& reportConflict) {
    for (auto at = state.mounted.begin(); at != state.mounted.end(); ++at)
        if (at->key == addon.key) {
            unservePack(state, *at);
            forgetAddonFiles(state, *at);
            state.mounted.erase(at);
            break;
        }
    const Pack& pack = *addon.pack;
    servePack(state, addon);
    for (PackEntryId id = 0; id < pack.index().fileCount(); ++id) {
        const std::string name(pack.entryPath(id));
        if (result) result->push_back(name);
        const auto previous = state.fileIndex.find(name);
        if (previous != state.fileIndex.end() && previous->second.workshopId != addon.workshopId && endsWith(name, kLuaSuffix))
            reportConflict(previous->second.workshopId, name);
        state.fileIndex[name] = IndexedFile{addon.workshopId, addon.key};
    }
    state.mounted.push_back(addon);
}

// Where 51630 copies a font: under cache/workshop/, with a gamemode's "gamemodes/<name>/content/" taken off the front.
std::string fontCopyPath(std::string_view name) {
    std::string_view rest = name;
    if (startsWith(name, kGamemodesPrefix)) {
        const size_t slash = name.find('/', kGamemodesPrefix.size());
        if (slash != std::string_view::npos && name.compare(slash, kGamemodeContent.size(), kGamemodeContent) == 0)
            rest = name.substr(slash + kGamemodeContent.size());
    }
    return std::string(kFontCacheFolder) + std::string(rest);
}

// The size IBaseFileSystem::Size reports: zero for a file that is not there.
uint64_t sizeOf(const FileSystem& files, const std::string& name, const char* pathId) {
    Location location;
    return files.locateFile(name, pathId, kFilterNone, location) ? location.size : 0;
}

}   // namespace

void servePack(AddonState& state, const MountedAddon& addon) {
    for (const char* pathId : kAddonPathIds) state.files->searchPaths().add(addon.diskPath, pathId, AddType::ToHead, addon.pack);
    if (!addon.title.empty()) state.files->searchPaths().add(addon.diskPath, addon.title.c_str(), AddType::ToTail, addon.pack);
}

void unservePack(AddonState& state, const MountedAddon& addon) {
    for (const char* pathId : kAddonPathIds) state.files->searchPaths().remove(addon.diskPath, pathId);
    if (!addon.title.empty()) state.files->searchPaths().remove(addon.diskPath, addon.title.c_str());
}

void extractAddonFonts(AddonState& state, const MountedAddon& addon) {
    FileSystem& files = *state.files;
    for (PackEntryId id = 0; id < addon.pack->index().fileCount(); ++id) {
        const std::string name(addon.pack->entryPath(id));
        if (!isAddonFontFile(name)) continue;
        const std::string target = fontCopyPath(name);
        // The stock code compares the sizes as the 32-bit values Size returns.
        if (static_cast<uint32_t>(sizeOf(files, name, kWorkshopPathId)) == static_cast<uint32_t>(sizeOf(files, target, kModPathId))) continue;
        std::string bytes;
        bool read = false;
        if (const std::unique_ptr<FileObject> source = files.open(name.c_str(), "rb", kWorkshopPathId)) {
            bytes.resize(source->size());
            read = bytes.empty() || source->read(bytes.data(), static_cast<int>(bytes.size())) == static_cast<int>(bytes.size());
        }
        if (!read) {
            DevWarning("Couldn't read '%s' - what's up with that?\n", name.c_str());
            continue;
        }
        files.createDirHierarchy(target.substr(0, target.rfind('/')), kModPathId);
        bool written = false;
        if (const std::unique_ptr<FileObject> copy = files.open(target.c_str(), "wb", kModPathId))
            written = bytes.empty() || copy->write(bytes.data(), static_cast<int>(bytes.size())) == static_cast<int>(bytes.size());
        if (written) Msg("Extracted '%s' from workshop addon\n", name.c_str());
        else DevWarning("Couldn't write '%s' - already in use?\n", target.c_str());
    }
}

// Only the addon's own file names can be indexed under its key, so those are the only ones looked up: the whole index is not
// walked for every mount and unmount.
void forgetAddonFiles(AddonState& state, const MountedAddon& addon) {
    if (!addon.pack) return;
    for (PackEntryId id = 0; id < addon.pack->index().fileCount(); ++id) {
        const auto found = state.fileIndex.find(std::string(addon.pack->entryPath(id)));
        if (found != state.fileIndex.end() && found->second.owner == addon.key) state.fileIndex.erase(found);
    }
}

bool mountAddonFile(AddonObject* self, const std::string& pathArgument, MountResult* result, uint64_t workshopId, uint64_t creationTime, int mode) {
    AddonState& state = *self->state;
    std::string path = pathArgument;
    if (startsWith(toLowerAscii(path), kWorkshopContentPrefix)) resolveWorkshopPath(self, path, workshopId);
    const std::string key = toLowerAscii(path);

    // An addon that is mounted already, or whose path is the start of this one, is not mounted again in mode 1.
    bool earlierMountWasLocal = false;
    for (const MountedAddon& mounted : state.mounted) {
        const bool samePlace = mounted.key == key || (mounted.key.size() <= path.size() && path.compare(0, mounted.key.size(), mounted.key) == 0);
        if (!samePlace) continue;
        earlierMountWasLocal = !mounted.serverDownloaded;
        if (mode == kMountModeIgnoreMounted) {
            Msg("Addon '%s' is already mounted, ignoring...\n", path.c_str());
            return true;
        }
        break;
    }

    std::string diskPath;
    const std::shared_ptr<GmaArchive> pack = parseAddonFile(*state.files, path, creationTime, diskPath);
    if (!pack) {
        Warning("Couldn't mount file [%s]\n", path.c_str());
        return false;
    }
    if (!canOpenForReading(*state.files, path)) {
        Warning("Couldn't mount file [%s] (invalid pack file)\n", path.c_str());
        return false;
    }

    const bool downloadedByServer = !earlierMountWasLocal && (mode == kMountModeIgnoreMounted || mode == kMountModeServerDownload);
    serve(state, MountedAddon{path, diskPath, key, workshopId, downloadedByServer, pack, pack->title()}, result, [&](uint64_t otherId, const std::string& name) {
        Warning("Addon '%s' (%llu) contains file from %llu: '%s'\n", pack->title().c_str(), static_cast<unsigned long long>(workshopId),
                static_cast<unsigned long long>(otherId), name.c_str());
    });
    extractAddonFonts(state, state.mounted.back());
    return true;
}

bool mountSubscription(AddonObject* self, SubscribedAddon& addon) {
    if (!addon.error.empty()) return false;
    if (!addon.flagC5) return true;   // nothing downloaded to mount
    AddonState& state = *self->state;
    FileSystem& files = *state.files;

    if (addon.flagC7) {   // a legacy item: a stale marker of an earlier update is removed
        const std::string marker = addon.cachePath + std::string(kOutdatedSuffix);
        Location location;
        if (files.locateFile(marker, kModPathId, kFilterNone, location)) files.removeFile(marker, kModPathId);
    }
    if (!callAddonSlot<bool>(self, addon_call::ShouldMount, addon.workshopId)) return true;

    if (!addon.flagC7) addon.cachePath = resolveWorkshopFile(self, addon.workshopId, true);
    const std::string path = addon.cachePath;
    const auto id = static_cast<unsigned long long>(addon.workshopId);
    if (path.empty()) {
        addon.error = "Missing file";
        Warning("Addon '%s' (%llu) doesn't have a file, nothing to mount...\n", addon.name.c_str(), id);
        // The stock code asks the game for the script host twice: once to see that there is one, once to call it.
        if (void* const game = gameInterface())
            if (callVirtual<void*>(game, game_slot::ScriptHost))
                if (void* const script = callVirtual<void*>(game, game_slot::ScriptHost))
                    callVirtual<void>(script, kScriptHostNotifySlot, "missing_addon_file", kNotifyMissingFile, addon.name.c_str());
        return false;
    }

    std::string diskPath;
    const std::shared_ptr<GmaArchive> pack = parseAddonFile(files, path, addon.size, diskPath);
    if (!pack) {
        addon.error = "Failed to parse addon file";
        Warning("Couldn't mount addon file '%s' from '%s' (%llu)\n", path.c_str(), addon.name.c_str(), id);
        return false;
    }
    if (addon.name.empty() || addon.workshopId == 0) addon.name = pack->title();
    addon.reserved94 = 0;
    if (!canOpenForReading(files, path)) {
        addon.error = "Failed to open addon file";
        Warning("Failed to open addon file '%s', not mounting!\n", path.c_str());
        return false;
    }

    serve(state, MountedAddon{path, diskPath, toLowerAscii(path), addon.workshopId, false, pack, addon.name}, nullptr, [&](uint64_t otherId, const std::string& name) {
        if (void* const listener = callAddonSlot<void*>(self, addon_call::Slot11Value)) {
            callVirtual<void>(listener, kLuaConflictCallbackSlot, addon.workshopId, otherId, name.c_str());
            return;
        }
        Warning("Addon '%s' (%llu) contains file from %llu: '%s'\n", addon.name.c_str(), id, static_cast<unsigned long long>(otherId), name.c_str());
    });
    for (PackEntryId entry = 0; entry < pack->index().fileCount(); ++entry)
        if (endsWith(pack->entryPath(entry), kModelSuffix)) ++addon.reserved94;
    extractAddonFonts(state, state.mounted.back());
    return true;
}

}   // namespace g64fs
