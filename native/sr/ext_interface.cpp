#include "ext_interface.h"

#include "model_build.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <string>

namespace g64dc::ext {

struct ModelBuild {
    std::shared_ptr<sr::ModelBuild> build;   // null once the renderer has gone
    sr::MdlHeader* header;
    const void* vtx;
    size_t vtxBytes;
    std::string name;
};

}   // namespace g64dc::ext

namespace sr {

namespace {

static_assert(sizeof(StudioHardwareData) == sizeof(g64dc::StudioHwDataImage), "the data cache owns the studiohwdata_t the build fills");

// The data cache keeps the files until the build is finished or cancelled.
std::shared_ptr<const void> borrowed(const void* memory) {
    return std::shared_ptr<const void>(memory, [](const void*) {});
}

std::chrono::nanoseconds durationOf(uint64_t ticks) {
    static const double nanosecondsPerTick = [] { LARGE_INTEGER frequency; QueryPerformanceFrequency(&frequency); return 1.0e9 / static_cast<double>(frequency.QuadPart); }();
    constexpr std::chrono::nanoseconds kLongest = std::chrono::hours(1);   // an endless one still does not wait for materials
    const double nanoseconds = static_cast<double>(ticks) * nanosecondsPerTick;
    return nanoseconds >= static_cast<double>(kLongest.count()) ? kLongest : std::chrono::nanoseconds(static_cast<int64_t>(nanoseconds));
}

}   // namespace

void completeModel(const ModelBuild& build, const FinishResult& finished, MdlHeader* header, const void* vtx, size_t vtxBytes, StudioHardwareData* hardwareData) {
    header->flags |= static_cast<int32_t>(finished.headerFlagsToSet);
    // As the game does: from here on the version says which layout the .vtx has (0x61DA0).
    if (build.shortVtxLayout()) header->version = (std::min)(header->version, kLastShortVtxVersion);
    if (HardwareModel* model = hardwareModelOf(hardwareData)) {
        const auto* bytes = static_cast<const uint8_t*>(vtx);
        model->optimizedData.assign(bytes, bytes + vtxBytes);
    }
}

void StudioRenderExt::attach(ModelBuildService& service, int hardwareBones, std::function<void(const char*)> report) {
    service_ = &service;
    hardwareBones_ = hardwareBones;
    report_ = std::move(report);
}

void StudioRenderExt::detach() {
    for (g64dc::ext::ModelBuild* handle : builds_) {
        service_->cancel(*handle->build);
        handle->build.reset();
    }
    builds_.clear();
    service_ = nullptr;
    report_ = nullptr;
}

void StudioRenderExt::forget(g64dc::ext::ModelBuild* build) {
    builds_.erase(std::remove(builds_.begin(), builds_.end(), build), builds_.end());
    delete build;
}

g64dc::ext::ModelBuild* StudioRenderExt::PrepareModel(const g64dc::ext::PrepareDesc& desc, G64Counter* done) {
    if (!service_ || !desc.studioHdr || !desc.vertexData || !desc.vtxData || !done) return nullptr;
    // The interface hands the header over read only; like LoadModel's caller, the data cache owns it and lets the build mark it.
    auto* header = static_cast<MdlHeader*>(const_cast<void*>(desc.studioHdr));
    PrepareInputs inputs;
    inputs.mdl = borrowed(header);
    inputs.mdlSize = (std::min)(static_cast<size_t>(header->length), desc.studioHdrBytes);   // a header that says it is longer than it is does not open
    inputs.vvd = borrowed(desc.vertexData);
    inputs.vvdSize = desc.vertexBytes;
    inputs.vtx = borrowed(desc.vtxData);
    inputs.vtxSize = desc.vtxBytes;
    inputs.options.hardwareBones = hardwareBones_;
    auto* handle = new g64dc::ext::ModelBuild{service_->prepare(inputs, G64_LOAD, done), header, desc.vtxData, desc.vtxBytes, desc.name ? desc.name : ""};
    builds_.push_back(handle);
    return handle;
}

g64dc::ext::FinishResult StudioRenderExt::FinishModel(g64dc::ext::ModelBuild* handle, g64dc::StudioHwDataImage* out, uint64_t budgetTicks) {
    if (!handle->build) {   // detached
        forget(handle);
        return g64dc::ext::FinishResult::Failed;
    }
    auto* hardwareData = reinterpret_cast<StudioHardwareData*>(out);
    FinishResult finished;
    std::string error;
    const auto budget = budgetTicks == g64dc::ext::kFinishAndWait ? kNoBudget : durationOf(budgetTicks);
    const BuildStatus status = service_->finish(*handle->build, hardwareData, budget, &finished, &error);
    if (status == BuildStatus::Pending) return g64dc::ext::FinishResult::Pending;
    if (status == BuildStatus::Ready) completeModel(*handle->build, finished, handle->header, handle->vtx, handle->vtxBytes, hardwareData);
    else if (report_) report_(("the mesh of " + handle->name + " could not be built: " + error).c_str());
    forget(handle);
    return status == BuildStatus::Ready ? g64dc::ext::FinishResult::Ready : g64dc::ext::FinishResult::Failed;
}

void StudioRenderExt::CancelModel(g64dc::ext::ModelBuild* handle) {
    if (handle->build) service_->cancel(*handle->build);
    forget(handle);
}

}   // namespace sr
