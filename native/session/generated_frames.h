// What the log says about generated frames (sa12/frame_generation_api.h): one line whenever generation starts or stops or the reason
// it does not run changes, and how many pictures were generated at the end of a stay on a map or server.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include "../sa12/frame_generation_api.h"

namespace session
{
class GeneratedFramesLog
{
public:
    using LogFn = void (*)(const char* format, ...);
    explicit GeneratedFramesLog(LogFn log) : log_(log) {}

    // Game thread, once per frame of the game. `map`: "" in the menu. Returns the pictures generated since the frame before.
    uint32_t Frame(const G64FrameGenerationState& now, const char* map, uint64_t milliseconds)
    {
        if (map_ != map)
        {
            EndStay();
            map_ = map;
        }
        // a new device counts from 0 again
        const auto generated = static_cast<uint32_t>(now.generated >= before_ ? now.generated - before_ : now.generated);
        before_ = now.generated;
        if (!map_.empty())
        {
            frames_++;
            generated_ += generated;
            wanted_ |= now.chosen != 0;
        }
        Tell(now, milliseconds);
        return generated;
    }

    // The player leaves the map, or the game ends.
    void EndStay()
    {
        if (wanted_ && frames_)
            log_("frame generation: %llu pictures generated between %llu frames of the game on %s", static_cast<unsigned long long>(generated_),
                 static_cast<unsigned long long>(frames_), map_.c_str());
        frames_ = generated_ = 0;
        wanted_ = false;
    }

private:
    struct Condition
    {
        bool chosen = false, running = false;
        const char* reason = "";
        bool operator==(const Condition& other) const
        {
            return chosen == other.chosen && running == other.running && (running || !chosen || !strcmp(reason, other.reason));
        }
    };

    // A condition is told once it has lasted: a menu opened for a moment is not worth two lines.
    void Tell(const G64FrameGenerationState& now, uint64_t milliseconds)
    {
        constexpr uint64_t LastsMs = 1000;
        const Condition condition{ now.chosen != 0, now.running != 0, now.reason ? now.reason : "" };
        if (!(condition == seen_))
        {
            seen_ = condition;
            seenAt_ = milliseconds;
        }
        if (seen_ == told_ || milliseconds - seenAt_ < LastsMs) return;
        if (!seen_.chosen) log_("frame generation: switched off");
        else if (seen_.running) log_("frame generation: runs, on a monitor of %u Hz", now.refreshHz);
        else log_("frame generation: %s: %s", told_.running ? "stopped" : "does not run", *seen_.reason ? seen_.reason : "no reason given");
        told_ = seen_;
    }

    const LogFn log_;
    std::string map_;
    uint64_t before_ = 0, frames_ = 0, generated_ = 0;      // the last two: of this stay
    bool wanted_ = false;                                   // the option was on in it
    Condition seen_, told_;
    uint64_t seenAt_ = 0;
};
}
