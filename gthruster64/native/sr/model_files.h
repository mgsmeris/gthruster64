// Where the model build finds the files of a model: the engine's own data cache (stock or ours, they answer the same interfaces). The header
// of a model is what the engine hands LoadModel; its vertex file is what VStudioDataCache005::CacheVertexData returns for it, and its
// .vtx is the memory LoadModel was given. The model's memory belongs to the data cache, which keeps it until it has cancelled or finished
// the build that reads it (docs/datacache-rewrite.md 4.3).
#pragma once
#include "studio_front.h"

#include <unordered_map>

namespace sr {

class EngineModelFiles final : public ModelFileSource {
public:
    // Both interfaces come from the engine's factory; null when the factory does not answer.
    static std::unique_ptr<EngineModelFiles> connect(CreateInterfaceFn factory);

    bool inputs(const void* studioHdr, const void* optimizedData, PrepareInputs* out) override;
    const void* studioHeader(MdlHandle handle) override;

private:
    EngineModelFiles(void* studioDataCache, void* mdlCache) : studioDataCache_(studioDataCache), mdlCache_(mdlCache) {}

    void* studioDataCache_;
    void* mdlCache_;
    std::unordered_map<const void*, const void*> vtxOf_;     // the .vtx of each header LoadModel saw, for the builds that have none (decals)
};

}   // namespace sr
