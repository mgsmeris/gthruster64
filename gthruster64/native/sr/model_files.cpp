#include "model_files.h"

#include "mdl_view.h"

namespace sr {

namespace {

constexpr char kStudioDataCacheInterface[] = "VStudioDataCache005";
constexpr char kMdlCacheInterface[] = "MDLCache004";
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
    return std::unique_ptr<EngineModelFiles>(new EngineModelFiles(studioDataCache, mdlCache));
}

bool EngineModelFiles::inputs(const void* studioHdr, const void* optimizedData, PrepareInputs* out) {
    if (!studioHdr || !optimizedData) return false;

    const void* vertexFile = callSlot<const void*>(studioDataCache_, kStudioDataCacheCacheVertexData, studioHdr);
    if (!vertexFile) return false;

    VvdView vvd;
    VtxView vtx;
    if (!vvd.open(vertexFile, ByteView::kUnbounded, nullptr) || !vtx.open(optimizedData, ByteView::kUnbounded, nullptr)) return false;
    out->mdl = borrowed(studioHdr);
    out->mdlSize = static_cast<size_t>(static_cast<const MdlHeader*>(studioHdr)->length);
    out->vvd = borrowed(vertexFile);
    out->vvdSize = vvd.extent();
    out->vtx = borrowed(optimizedData);
    out->vtxSize = vtx.extent();
    return true;
}

const void* EngineModelFiles::studioHeader(MdlHandle handle) {
    return callSlot<const void*>(mdlCache_, kMdlCacheGetStudioHdr, handle);
}

StudioHardwareData* EngineModelFiles::hardwareData(MdlHandle handle) {
    return callSlot<StudioHardwareData*>(mdlCache_, kMdlCacheGetHardwareData, handle);
}

}   // namespace sr
