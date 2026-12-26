#include "model_files.h"

#include "mdl_view.h"

#include <algorithm>
#include <cstdint>

namespace sr {

namespace {

constexpr char kStudioDataCacheInterface[] = "VStudioDataCache005";
constexpr char kMdlCacheInterface[] = "MDLCache004";
constexpr int kAppSystemQueryInterface = 2;
constexpr int kStudioDataCacheCacheVertexData = 6;
constexpr int kMdlCacheGetStudioHdr = 10;
constexpr int kMdlCacheGetHardwareData = 11;

// A virtual call on an engine object, slot `index` of its vtable, by the platform's member call convention.
template <class Result, class... Arguments>
Result callSlot(void* object, int index, Arguments... arguments) {
    using Function = Result (*)(void*, Arguments...);
    const auto* table = *static_cast<void* const* const*>(object);
    return reinterpret_cast<Function>(table[index])(object, arguments...);
}

std::shared_ptr<const void> borrowed(const void* memory) {
    return std::shared_ptr<const void>(memory, [](const void*) {});
}

}   // namespace

std::unique_ptr<EngineModelFiles> EngineModelFiles::connect(CreateInterfaceFn factory) {
    void* studioDataCache = factory(kStudioDataCacheInterface, nullptr);
    void* mdlCache = factory(kMdlCacheInterface, nullptr);
    if (!studioDataCache || !mdlCache) return nullptr;
    return std::unique_ptr<EngineModelFiles>(new EngineModelFiles(studioDataCache, mdlCache,
        static_cast<g64dc::ext::IG64DataCache*>(callSlot<void*>(mdlCache, kAppSystemQueryInterface, g64dc::ext::kDataCacheName))));
}

bool EngineModelFiles::inputs(const void* studioHdr, const void* optimizedData, size_t optimizedBytes, PrepareInputs* out) {
    if (!studioHdr || !optimizedData) return false;

    const void* vertexFile = callSlot<const void*>(studioDataCache_, kStudioDataCacheCacheVertexData, studioHdr);
    if (!vertexFile) return false;

    // A size worked out from a file's own offsets is only as good as the file, so it is the last resort.
    g64dc::ext::IG64DataCache::FileSizes known;
    if (ours_) ours_->GetFileSizes(studioHdr, optimizedData, &known);
    if (!optimizedBytes) optimizedBytes = known.vtx;
    size_t vertexBytes = known.vertexes;
    // A header that says it is longer than it is does not open.
    const size_t headerBytes = std::min(static_cast<size_t>(static_cast<const MdlHeader*>(studioHdr)->length), known.header ? known.header : SIZE_MAX);
    if (!vertexBytes) {
        VvdView vvd;
        if (!vvd.open(vertexFile, ByteView::kUnbounded, nullptr)) return false;
        vertexBytes = vvd.extent();
    }
    if (!optimizedBytes) {
        MdlView mdl;
        VtxView vtx;
        if (!mdl.open(studioHdr, headerBytes, nullptr) || !vtx.open(optimizedData, ByteView::kUnbounded, mdl, nullptr)) return false;
        optimizedBytes = vtx.extent();
    }
    out->mdl = borrowed(studioHdr);
    out->mdlSize = headerBytes;
    out->vvd = borrowed(vertexFile);
    out->vvdSize = vertexBytes;
    out->vtx = borrowed(optimizedData);
    out->vtxSize = optimizedBytes;
    return true;
}

const void* EngineModelFiles::studioHeader(MdlHandle handle) {
    return callSlot<const void*>(mdlCache_, kMdlCacheGetStudioHdr, handle);
}

StudioHardwareData* EngineModelFiles::hardwareData(MdlHandle handle) {
    return callSlot<StudioHardwareData*>(mdlCache_, kMdlCacheGetHardwareData, handle);
}

bool EngineModelFiles::loadingHardwareData(MdlHandle handle) {
    return ours_ && ours_->IsLoading(handle, static_cast<int>(g64dc::DataType::StudioHwData));
}

StudioHardwareData* EngineModelFiles::finishHardwareData(const void* studioHdr) {
    return ours_ ? reinterpret_cast<StudioHardwareData*>(ours_->FinishHardwareData(studioHdr)) : nullptr;
}

}   // namespace sr
