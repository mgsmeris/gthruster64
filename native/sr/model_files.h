// Where the model build finds the files of a model: the engine's own data cache (stock or ours, they answer the same interfaces). The header
// of a model is what the engine hands LoadModel; its vertex file is what VStudioDataCache005::CacheVertexData returns for it, and its
// .vtx is the memory LoadModel was given, valid only during that call with the stock data cache (a later rebuild passes the copy its
// HardwareModel keeps). The header and vertex file belong to the data cache, which keeps them until it has cancelled or finished
// the build that reads them (docs/datacache-rewrite.md 4.3).
#pragma once
#include "studio_front.h"
#include "../dc/gmod/g64_ext.h"

namespace sr {

class EngineModelFiles final : public ModelFileSource {
public:
    // Both interfaces come from the engine's factory; null when the factory does not answer.
    static std::unique_ptr<EngineModelFiles> connect(CreateInterfaceFn factory);

    bool inputs(const void* studioHdr, const void* optimizedData, size_t optimizedBytes, PrepareInputs* out) override;
    const void* studioHeader(MdlHandle handle) override;
    StudioHardwareData* hardwareData(MdlHandle handle) override;
    bool loadingHardwareData(MdlHandle handle) override;
    StudioHardwareData* finishHardwareData(const void* studioHdr) override;

private:
    EngineModelFiles(void* studioDataCache, void* mdlCache, g64dc::ext::IG64DataCache* ours)
        : studioDataCache_(studioDataCache), mdlCache_(mdlCache), ours_(ours) {}

    void* studioDataCache_;
    void* mdlCache_;
    g64dc::ext::IG64DataCache* ours_;   // knows the sizes of the files and what is being loaded; null with the game's data cache
};

}   // namespace sr
