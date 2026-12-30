#include "ext_interface.h"

#include "mdl_cache.h"

namespace g64dc {
namespace {

class DataCacheExtension final : public ext::IG64DataCache {
public:
    void GetStats(ext::DcStats* stats) override { modelCache().getStats(stats); }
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
