// The shader runtime of a material system that records its frames: the materials tell it when a change concerns draws that are recorded
// and not yet executed.
//
// Hardly anything has to wait. A recorded draw reads the copies of the variables and the shader state it was recorded with (VarBlock),
// never the material's own, and its buffer holds them until it has been executed.
#pragma once
#include <thread>

#include "render_queue.h"
#include "shader_services.h"

namespace g64ms {

class SynchronisedRuntime final : public MaterialShaderRuntime {
public:
    // A replaced state goes with the frame that draws with it, at most three frames later. A script that remakes and draws materials
    // without end within a frame waits after this many, some ten megabytes of variables and shader caches.
    static constexpr int kMaxReplacedPerFrame = 512;

    SynchronisedRuntime(MaterialShaderRuntime& inner, RenderQueue& queue) : inner_(inner), queue_(queue) {}
    void initialiseMaterial(Material& material) override { inner_.initialiseMaterial(material); }
    void recomputeState(Material& material) override { inner_.recomputeState(material); }
    void drawMesh(Material& material, int vertexCompression) override { inner_.drawMesh(material, vertexCompression); }

    // The recorder's context, which knows the material bound last.
    void onMaterialGone(void (*forget)(void* self, const Material& material), void* self) {
        forget_ = forget;
        forgetSelf_ = self;
    }
    void materialGone(const Material& material) override {
        if (forget_ && queue_.onRecorder()) forget_(forgetSelf_, material);
    }

    void finishDraws() override {
        if (mayWait()) queue_.drain();
    }
    void stateReplaced() override {
        if (!mayWait()) return;
        if (replacedInFrame_ != queue_.frameNumber()) {
            replacedInFrame_ = queue_.frameNumber();
            replaced_ = 0;
        }
        if (++replaced_ < kMaxReplacedPerFrame) return;
        replaced_ = 0;
        queue_.drain();
    }

private:
    // Whoever runs the queue never waits for it; without a render thread only the recorder can have the frame drawn.
    bool mayWait() const {
        return queue_.threaded() ? std::this_thread::get_id() != queue_.executorThread() : queue_.onRecorder() && !queue_.onExecutor();
    }

    MaterialShaderRuntime& inner_;
    RenderQueue& queue_;
    uint64_t replacedInFrame_ = 0;   // game thread, as replaced_
    int replaced_ = 0;
    void (*forget_)(void* self, const Material& material) = nullptr;
    void* forgetSelf_ = nullptr;
};

}   // namespace g64ms
