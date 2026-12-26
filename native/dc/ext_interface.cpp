#include "ext_interface.h"

#include "mdl_cache.h"

namespace g64dc {
namespace {

class DataCacheExtension final : public ext::IG64DataCache {
public:
    void Prefetch(const char* name, G64Priority priority) override { modelCache().prefetchModel(name, priority); }
    void GetStats(ext::DcStats* stats) override { modelCache().getStats(stats); }
    void SetIdleCallback(void (*callback)(void*), void* context) override { modelCache().setIdleCallback(callback, context); }
    bool WaitIdle(int timeoutMs) override { return modelCache().waitIdle(timeoutMs); }
    void SetMapName(const char* name) override { modelCache().setMapName(name); }
    void SetWarmListDirectory(const char* directory) override { modelCache().setWarmListDirectory(directory); }
    void GetFileSizes(const void* studioHdr, const void* vtx, FileSizes* sizes) override { *sizes = modelCache().fileSizes(studioHdr, vtx); }
    bool IsLoading(MdlHandle handle, int type) override { return modelCache().isLoading(handle, type); }
    StudioHwDataImage* FinishHardwareData(const void* studioHdr) override { return modelCache().finishHardwareData(studioHdr); }
};

}   // namespace

ext::IG64DataCache* dataCacheExtension() {
    static DataCacheExtension object;
    return &object;
}

}   // namespace g64dc
