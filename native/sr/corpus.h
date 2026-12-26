// The model corpus: every .mdl in a set of VPKs, checked against its .vvd and .vtx with mdl_view.
// Test and tool code only (it reads the game's packs through the filesystem rewrite's VPK reader); the DLL does not link it.
#pragma once
#include "mdl_view.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sr {

// A set of mounted packs searched in mount order, as the engine's search path does.
class PackLibrary {
public:
    PackLibrary();
    ~PackLibrary();
    PackLibrary(const PackLibrary&) = delete;
    PackLibrary& operator=(const PackLibrary&) = delete;

    // Mounts each "_dir.vpk"; returns how many could be read.
    size_t mount(const std::vector<std::string>& packs);
    // Adds the .mdl files directly in a folder, with the files beside them, under "models/". Mounted packs come first.
    void mountFolder(const std::string& folder);
    // Every "models/**/*.mdl", sorted, each name once.
    std::vector<std::string> modelPaths() const;
    bool read(const std::string& path, std::vector<uint8_t>& out) const;
    // The .mdl, and for a model with geometry its .vvd and the first .vtx of dx90, dx80, sw. False when the .mdl is missing.
    bool loadModel(const std::string& mdlPath, ModelFiles& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct CorpusOptions {
    std::vector<std::string> packs;      // paths of "_dir.vpk" files
    size_t maxModels = 0;                // 0 = all
    unsigned threads = 8;
    size_t failuresKept = 40;
};

struct CorpusReport {
    size_t packsMounted = 0;
    size_t mdlFiles = 0;
    size_t withGeometry = 0;             // models that have a .vvd and a .vtx
    size_t withoutGeometry = 0;          // animation-only and physics-only models: header and tables only
    size_t unreadable = 0;
    size_t failures = 0;
    size_t flexedModels = 0, eyeModels = 0, modelsWithFixups = 0, multiLodModels = 0;
    size_t meshVertexSumMismatch = 0;    // models whose meshes' vertex counts do not add up (soft invariant)
    size_t meshLodCountMismatch = 0;     // models with a mesh whose per-LOD vertex counts break the rule above (soft invariant)
    size_t compressedVvd = 0;            // refused by stock ("model verts have been compressed")
    int64_t meshes = 0, stripGroups = 0, strips = 0, vertices = 0, indices = 0;
    int minVersion = 1000, maxVersion = 0;
    std::vector<std::string> failureLines;
};

CorpusReport walkCorpus(const CorpusOptions& options);

// Paths of the game's packs that can hold models: <game>\garrysmod\*_dir.vpk and <game>\sourceengine\*_dir.vpk.
std::vector<std::string> defaultPacks(const std::string& gameDirectory);

}   // namespace sr
