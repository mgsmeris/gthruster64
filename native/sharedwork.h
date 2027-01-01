// A job made of steps that depend on each other, shared with a few threads of the process's thread pool.
//
// Each thread asks the job for a step again and again. A step is whatever is ready at that moment, so the stages of a
// job (unpacking, pixels, scaling) overlap. The thread that waits for the job takes part: when no other thread comes, it
// does all steps alone. A job must therefore offer its steps in an order in which one thread can finish it.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <atomic>
#include <cstdint>
#include <memory>

#include "parallelfor.h"

namespace sharedwork
{
enum class Turn
{
    Worked,
    Nothing,                                                               // later steps wait for ones that other threads are doing
    Over                                                                   // every step is taken
};

class Job
{
public:
    virtual ~Job() = default;

    // Lets up to `helpers` pool threads join. They work with the floating-point mode of the calling thread.
    static void Start(const std::shared_ptr<Job>& job, uint32_t helpers)
    {
        job->rounding_ = _mm_getcsr();
        helpers = (std::min)(helpers, parallelfor::MaxHelpers());
        for (uint32_t i = 0; i < helpers; i++)
        {
            auto share = std::make_unique<std::shared_ptr<Job>>(job);
            if (!TrySubmitThreadpoolCallback(Help, share.get(), nullptr)) break;
            share.release();
        }
    }

    // Takes part until the job is done and no thread is in it any more; one that starts later touches only the job itself.
    // False when a step has failed.
    bool Finish()
    {
        TakeSteps();
        closed_ = true;
        for (int spin = 0; inside_; spin++)
            if (spin < SpinsBeforeYield) _mm_pause(); else SwitchToThread();
        return !failed_;
    }

protected:
    virtual Turn Step() = 0;

    void Fail() { failed_ = true; }
    bool Failed() const { return failed_.load(std::memory_order_relaxed); }

    // For a step that follows another one closely. False when that one will not get there, because the job has failed.
    template <class Condition>
    bool WaitUntil(const Condition& condition) const
    {
        for (int spin = 0; !condition(); spin++)
        {
            if (Failed()) return false;
            if (spin < SpinsBeforeYield) _mm_pause(); else SwitchToThread();
        }
        return true;
    }

private:
    static constexpr int SpinsBeforeYield = 4000;

    void TakeSteps()
    {
        for (int idle = 0; !Failed();)
        {
            const Turn turn = Step();
            if (turn == Turn::Over) return;
            if (turn == Turn::Worked) idle = 0;
            else if (++idle < SpinsBeforeYield) _mm_pause();
            else SwitchToThread();
        }
    }
    static void CALLBACK Help(PTP_CALLBACK_INSTANCE, void* context)
    {
        const std::unique_ptr<std::shared_ptr<Job>> share(static_cast<std::shared_ptr<Job>*>(context));
        Job& job = **share;
        job.inside_++;                                                     // before closed_ is read: Finish writes and reads in the other order
        if (!job.closed_)
        {
            const unsigned saved = _mm_getcsr();
            _mm_setcsr(job.rounding_);
            job.TakeSteps();
            _mm_setcsr(saved);
        }
        job.inside_--;
    }

    std::atomic<int> inside_{ 0 };
    std::atomic<bool> closed_{ false }, failed_{ false };
    unsigned rounding_ = 0;
};
}
