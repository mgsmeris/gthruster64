#include "model_build.h"

namespace sr {

std::shared_ptr<ModelBuild> ModelBuildService::prepare(const PrepareInputs& inputs) {
    auto build = std::make_shared<ModelBuild>();
    build->inputs_ = inputs;
    jobs_.submit([build] {
        using Stage = ModelBuild::Stage;
        const PrepareInputs& in = build->inputs_;
        const bool ok = build->mdl_.open(in.mdl.get(), in.mdlSize, &build->error_) && build->vvd_.open(in.vvd.get(), in.vvdSize, &build->error_) &&
                        build->vtx_.open(in.vtx.get(), in.vtxSize, build->mdl_, &build->error_) &&
                        prepareModel(build->mdl_, build->vvd_, build->vtx_, in.options, &build->data_, &build->error_);
        build->stage_.store(ok ? Stage::Prepared : Stage::PreparingFailed, std::memory_order_release);
    });
    return build;
}

void ModelBuildService::submitGeometryJobs(const std::shared_ptr<ModelBuild>& build) {
    build->outputs_.assign(build->geometryJobs_.size(), GeometryOutput{});
    for (size_t j = 0; j < build->geometryJobs_.size(); ++j) {
        jobs_.submit([build, j, &geometry = geometry_] {
            GeometryOutput output;
            runGeometryJob(build->data_, build->geometryJobs_[j], geometry, &output);
            std::lock_guard<std::mutex> lock(build->mutex_);
            if (build->cancelled_) {
                if (output.handle != kNoGeometry) geometry.releaseGeometry(output.handle);
            } else {
                build->outputs_[j] = std::move(output);
            }
            build->jobsDone_.fetch_add(1, std::memory_order_release);
        });
    }
}

BuildStatus ModelBuildService::finish(ModelBuild& build, StudioHardwareData* hardwareData, std::chrono::nanoseconds budget, FinishResult* result, std::string* error) {
    using Stage = ModelBuild::Stage;
    const auto start = std::chrono::steady_clock::now();
    const auto fail = [&](const std::string& reason) {
        *error = reason;
        build.stage_.store(Stage::Cancelled, std::memory_order_release);
        return BuildStatus::Failed;
    };

    Stage stage = build.stage_.load(std::memory_order_acquire);
    if (stage == Stage::Preparing) return BuildStatus::Pending;
    if (stage == Stage::PreparingFailed) return fail(build.error_);
    if (stage == Stage::Done) return BuildStatus::Ready;
    if (stage == Stage::Cancelled) return fail("the build was cancelled");

    if (stage == Stage::Prepared) {
        build.infos_.assign(static_cast<size_t>(build.mdl_.header().numTextures), MaterialInfo{});
        build.stage_.store(Stage::Materials, std::memory_order_relaxed);
        stage = Stage::Materials;
    }
    if (stage == Stage::Materials) {
        const int total = build.mdl_.header().numTextures;
        while (build.nextTexture_ < total) {
            build.infos_[static_cast<size_t>(build.nextTexture_)] = resolveMaterial(build.mdl_, materials_, build.nextTexture_, &build.headerFlags_);
            ++build.nextTexture_;
            if (build.nextTexture_ < total && std::chrono::steady_clock::now() - start >= budget) return BuildStatus::Pending;
        }
        build.geometryJobs_ = planGeometry(build.mdl_, build.data_, build.infos_);
        build.stage_.store(Stage::Geometry, std::memory_order_relaxed);
    }

    if (!build.geometrySubmitted_) {
        build.geometrySubmitted_ = true;
        submitGeometryJobs(build.shared_from_this());
    }
    if (build.jobsDone_.load(std::memory_order_acquire) < build.geometryJobs_.size()) return BuildStatus::Pending;

    // Every job has stored its output; the lock only orders this read against a concurrent cancel().
    std::vector<GeometryOutput> outputs;
    {
        std::lock_guard<std::mutex> lock(build.mutex_);
        outputs = std::move(build.outputs_);
    }
    for (const GeometryOutput& output : outputs)
        if (output.handle != kNoGeometry && !geometry_.isResident(output.handle)) {
            std::lock_guard<std::mutex> lock(build.mutex_);
            build.outputs_ = std::move(outputs);
            return BuildStatus::Pending;
        }

    *result = FinishResult();
    result->headerFlagsToSet = build.headerFlags_;
    const bool published = publishModel(build.mdl_, std::move(build.data_), build.infos_, build.geometryJobs_, std::move(outputs), geometry_, hardwareData, result, error);
    if (!published) {
        build.stage_.store(Stage::Cancelled, std::memory_order_release);
        return BuildStatus::Failed;
    }
    build.stage_.store(Stage::Done, std::memory_order_release);
    return BuildStatus::Ready;
}

void ModelBuildService::cancel(ModelBuild& build) {
    if (build.stage_.load(std::memory_order_acquire) == ModelBuild::Stage::Done) return;
    std::lock_guard<std::mutex> lock(build.mutex_);
    build.cancelled_ = true;
    for (GeometryOutput& output : build.outputs_)
        if (output.handle != kNoGeometry) geometry_.releaseGeometry(output.handle);
    build.outputs_.clear();
    build.stage_.store(ModelBuild::Stage::Cancelled, std::memory_order_release);
}

}   // namespace sr
