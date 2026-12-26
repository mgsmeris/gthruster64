#include "corpus.h"

#include "fs/vpk.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>
#include <thread>

namespace sr {

using g64fs::VpkArchive;

struct PackLibrary::Impl {
    std::vector<std::shared_ptr<VpkArchive>> archives;
    std::vector<std::filesystem::path> folders;
};

namespace {

const std::string kModels = "models/";

bool readEntry(const VpkArchive& archive, g64fs::PackEntryId entry, std::vector<uint8_t>& out) {
    out.resize(archive.entrySize(entry));
    return g64fs::readEntry(archive, entry, out.data());
}

void collectModels(const VpkArchive& archive, const std::string& directory, std::vector<std::string>& out) {
    std::vector<std::string> subdirectories;
    archive.forEachInDirectory(directory, [&](std::string_view name, bool isDirectory) {
        if (isDirectory) subdirectories.emplace_back(name);
        else if (name.size() > 4 && name.substr(name.size() - 4) == ".mdl") out.push_back(directory + "/" + std::string(name));
    });
    for (const std::string& child : subdirectories) collectModels(archive, directory + "/" + child, out);
}

std::string replaceExtension(const std::string& path, const char* extension) {
    return path.substr(0, path.size() - 4) + extension;
}

}   // namespace

PackLibrary::PackLibrary() : impl_(std::make_unique<Impl>()) {}
PackLibrary::~PackLibrary() = default;

size_t PackLibrary::mount(const std::vector<std::string>& packs) {
    size_t mounted = 0;
    for (const std::string& path : packs) {
        std::string error;
        if (std::shared_ptr<VpkArchive> archive = VpkArchive::mount(path, error)) {
            impl_->archives.push_back(std::move(archive));
            ++mounted;
        }
    }
    return mounted;
}

void PackLibrary::mountFolder(const std::string& folder) { impl_->folders.emplace_back(folder); }

std::vector<std::string> PackLibrary::modelPaths() const {
    std::vector<std::string> paths;
    for (const auto& folder : impl_->folders)
        for (const auto& file : std::filesystem::directory_iterator(folder))
            if (file.path().extension() == ".mdl") paths.push_back(kModels + file.path().filename().string());
    for (const auto& archive : impl_->archives) collectModels(*archive, "models", paths);
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    return paths;
}

bool PackLibrary::read(const std::string& path, std::vector<uint8_t>& out) const {
    for (const auto& archive : impl_->archives) {
        if (const g64fs::PackEntryId entry = archive->find(path); entry != g64fs::kNoPackEntry) return readEntry(*archive, entry, out);
    }
    for (const auto& folder : impl_->folders) {
        std::ifstream file(folder / path.substr((std::min)(path.size(), kModels.size())), std::ios::binary);
        if (!file) continue;
        out.assign(std::istreambuf_iterator<char>(file), {});
        return true;
    }
    return false;
}

bool PackLibrary::loadModel(const std::string& mdlPath, ModelFiles& out) const {
    out = ModelFiles();
    if (!read(mdlPath, out.mdl)) return false;
    // Animation-only and physics-only models have no geometry: the vertex and index files stay empty.
    if (!read(replaceExtension(mdlPath, ".vvd"), out.vvd)) return true;
    for (const char* extension : {".dx90.vtx", ".dx80.vtx", ".sw.vtx"})
        if (read(replaceExtension(mdlPath, extension), out.vtx)) return true;
    out.vvd.clear();
    return true;
}

namespace {

struct ModelResult {
    bool unreadable = false, hasGeometry = false, compressed = false;
    std::string failure;
    MdlStats mdl;
    VvdStats vvd;
    VtxStats vtx;
    int version = 0, lods = 0;
};

ModelResult checkModel(const PackLibrary& packs, const std::string& path) {
    ModelResult result;
    ModelFiles files;
    if (!packs.loadModel(path, files)) {
        result.unreadable = true;
        return result;
    }
    MdlView mdl;
    std::string error;
    if (!mdl.open(files.mdl.data(), files.mdl.size(), &error)) {
        result.failure = error;
        return result;
    }
    result.version = mdl.header().version;
    result.failure = mdl.validate(&result.mdl);
    if (!result.failure.empty()) return result;

    if (files.vvd.empty() || files.vtx.empty()) {
        if (result.mdl.meshes != 0) result.failure = "has meshes but no .vvd or .vtx";
        return result;
    }
    result.hasGeometry = true;

    VvdView vvd;
    if (!vvd.open(files.vvd.data(), files.vvd.size(), &error)) {
        result.compressed = error.find("compressed") != std::string::npos;
        result.failure = error;
        return result;
    }
    if (vvd.header().checksum != mdl.header().checksum) {
        result.failure = "vvd checksum differs from the .mdl";
        return result;
    }
    if (!(result.failure = vvd.validate(&result.vvd)).empty()) {
        result.failure = "vvd: " + result.failure;
        return result;
    }
    if (result.vvd.flatVertices != result.mdl.vertices) {
        result.failure = "vvd holds " + std::to_string(result.vvd.flatVertices) + " vertices, the models add up to " + std::to_string(result.mdl.vertices);
        return result;
    }

    VtxView vtx;
    if (!vtx.open(files.vtx.data(), files.vtx.size(), mdl, &error)) {
        result.failure = error;
        return result;
    }
    result.lods = vtx.header().numLods;
    if (!(result.failure = vtx.validate(mdl, &result.vtx)).empty()) {
        result.failure = "vtx: " + result.failure;
        return result;
    }
    // The shim sizes the blocks it records from the files' own offsets; they must land on the real sizes.
    if (vtx.extent() > files.vtx.size()) result.failure = "vtx extent reaches beyond the file";
    else if (vvd.extent() > files.vvd.size()) result.failure = "vvd extent reaches beyond the file";
    return result;
}

void merge(CorpusReport& into, const CorpusReport& from, size_t failuresKept) {
    into.unreadable += from.unreadable;
    into.failures += from.failures;
    into.compressedVvd += from.compressedVvd;
    into.withGeometry += from.withGeometry;
    into.withoutGeometry += from.withoutGeometry;
    into.flexedModels += from.flexedModels;
    into.eyeModels += from.eyeModels;
    into.modelsWithFixups += from.modelsWithFixups;
    into.multiLodModels += from.multiLodModels;
    into.meshVertexSumMismatch += from.meshVertexSumMismatch;
    into.meshLodCountMismatch += from.meshLodCountMismatch;
    into.meshes += from.meshes;
    into.stripGroups += from.stripGroups;
    into.strips += from.strips;
    into.vertices += from.vertices;
    into.indices += from.indices;
    into.minVersion = std::min(into.minVersion, from.minVersion);
    into.maxVersion = std::max(into.maxVersion, from.maxVersion);
    for (const std::string& line : from.failureLines)
        if (into.failureLines.size() < failuresKept) into.failureLines.push_back(line);
}

void tally(CorpusReport& report, const ModelResult& result, const std::string& path) {
    if (result.unreadable) {
        ++report.unreadable;
        return;
    }
    report.minVersion = std::min(report.minVersion, result.version);
    report.maxVersion = std::max(report.maxVersion, result.version);
    if (!result.failure.empty()) {
        ++report.failures;
        if (result.compressed) ++report.compressedVvd;
        report.failureLines.push_back(path + ": " + result.failure);
        return;
    }
    if (!result.hasGeometry) {
        ++report.withoutGeometry;
        return;
    }
    ++report.withGeometry;
    report.flexedModels += result.mdl.flexes > 0;
    report.eyeModels += result.mdl.eyeballs > 0;
    report.modelsWithFixups += result.vvd.fixups > 0;
    report.multiLodModels += result.lods > 1;
    report.meshVertexSumMismatch += result.mdl.meshVertexSumMismatch > 0;
    report.meshLodCountMismatch += result.mdl.meshLodCountMismatch > 0;
    report.meshes += result.vtx.meshes;
    report.stripGroups += result.vtx.stripGroups;
    report.strips += result.vtx.strips;
    report.vertices += result.vtx.vertices;
    report.indices += result.vtx.indices;
}

}   // namespace

std::vector<std::string> defaultPacks(const std::string& gameDirectory) {
    namespace fs = std::filesystem;
    std::vector<std::string> packs;
    for (const char* folder : {"garrysmod", "sourceengine"}) {
        std::error_code ignored;
        for (const auto& entry : fs::directory_iterator(fs::path(gameDirectory) / folder, ignored)) {
            const std::string name = entry.path().filename().string();
            if (name.size() > 8 && name.compare(name.size() - 8, 8, "_dir.vpk") == 0) packs.push_back(entry.path().string());
        }
    }
    std::sort(packs.begin(), packs.end());
    return packs;
}

CorpusReport walkCorpus(const CorpusOptions& options) {
    CorpusReport report;
    PackLibrary packs;
    report.packsMounted = packs.mount(options.packs);
    std::vector<std::string> models = packs.modelPaths();
    if (options.maxModels && models.size() > options.maxModels) models.resize(options.maxModels);
    report.mdlFiles = models.size();

    std::atomic<size_t> next{0};
    std::mutex mergeLock;
    const auto work = [&] {
        CorpusReport local;
        for (size_t i = next++; i < models.size(); i = next++) tally(local, checkModel(packs, models[i]), models[i]);
        std::lock_guard<std::mutex> lock(mergeLock);
        merge(report, local, options.failuresKept);
    };
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < std::max(1u, options.threads); ++t) threads.emplace_back(work);
    for (std::thread& thread : threads) thread.join();
    return report;
}

}   // namespace sr
