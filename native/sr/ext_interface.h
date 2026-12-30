// G64StudioRender001, the model build the data cache drives itself (docs/datacache-rewrite.md 4.3): StudioRenderFront::LoadModel in
// steps, so that a model which comes into the game costs the game thread a few steps spread over frames instead of a wait for workers.
#pragma once
#include "../dc/gmod/g64_ext.h"

#include <functional>
#include <vector>

namespace sr {

class ModelBuildService;
class ModelBuild;
struct FinishResult;
struct MdlHeader;

// What LoadModel leaves behind in the header once the build is ready: the bits the materials add to it, and the version that names the
// layout of the .vtx.
void completeModel(const ModelBuild& build, const FinishResult& finished, MdlHeader* header);

class StudioRenderExt final : public g64dc::ext::IG64StudioRender {
public:
    // Between attach and detach models are built; outside, PrepareModel answers null and the data cache calls LoadModel. Game thread.
    void attach(ModelBuildService& service, int hardwareBones, std::function<void(const char* what)> report);
    // Ends every build in flight; the data cache still finishes (as failed) or cancels each.
    void detach();

    g64dc::ext::ModelBuild* PrepareModel(const g64dc::ext::PrepareDesc& desc, G64Counter* done) override;
    g64dc::ext::FinishResult FinishModel(g64dc::ext::ModelBuild* build, g64dc::StudioHwDataImage* out, uint64_t budgetTicks) override;
    void CancelModel(g64dc::ext::ModelBuild* build) override;

private:
    void forget(g64dc::ext::ModelBuild* build);

    ModelBuildService* service_ = nullptr;
    int hardwareBones_ = 0;
    std::function<void(const char*)> report_;
    std::vector<g64dc::ext::ModelBuild*> builds_;   // in flight
};

}   // namespace sr
