// The model build's workers (sr::JobSystem) on the shared scheduler of gthruster64_core.dll.
#pragma once
#include "../core/g64core.h"
#include "model_build.h"

#include <functional>
#include <memory>

extern "C" const G64Core* G64CoreGet();

namespace sr {

class CoreJobs final : public JobSystem {
public:
    explicit CoreJobs(const G64Core& core) : core_(core) {}

    void submit(std::function<void()> job, G64Priority priority, G64Counter* done) override {
        auto* owned = new std::function<void()>(std::move(job));
        core_.Submit(
            [](void* context) {
                std::unique_ptr<std::function<void()>> job(static_cast<std::function<void()>*>(context));
                (*job)();
            },
            owned, priority, done);
    }
    void wait(G64Counter& done, G64Priority help) override { core_.Wait(&done, help); }

private:
    const G64Core& core_;
};

}   // namespace sr
