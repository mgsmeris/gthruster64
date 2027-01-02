// Offline test of when frames are generated (render/frame_generation_policy.h): a game of a given speed is played to the policy
// with a clock of its own, and each rule is driven to its edge. No graphics card. Exits 1 on a failure.
#include "frame_generation_policy.h"

#include <cstdio>
#include <cstring>

namespace {

using g64fg::Policy;
using g64fg::PolicyInput;
using g64fg::PolicyOutput;

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "  ok  " : "  FAIL", what);
    failures += !ok;
}

constexpr double kDegrees = 3.14159265358979 / 180;

// A game standing still in a map, on a 144 Hz monitor.
struct Game {
    Policy policy;
    PolicyInput in{};
    double now = 1e9;
    uint32_t generated = 0, held = 0, off = 0, resets = 0, switches = 0;
    G64FgMode mode = G64FgMode::Off;

    Game() {
        in.optionOn = in.chainReady = in.generatorReady = in.windowInFront = true;
        in.refreshHz = 144;
        in.verticalFov = 1.0f;
        in.forward[0] = 1;
        scene(true);
    }
    void scene(bool there) { in.sceneFinished = in.viewValid = in.motionReady = there; }
    void look(double degrees) {
        in.forward[0] = static_cast<float>(std::cos(degrees * kDegrees));
        in.forward[1] = static_cast<float>(std::sin(degrees * kDegrees));
    }
    PolicyOutput frame(double fps) { return frameOf(1000 / fps); }
    PolicyOutput frameOf(double ms) {
        now += ms * 1e6;
        in.nowNs = static_cast<uint64_t>(now);
        const PolicyOutput out = policy.frame(in);
        switches += (out.mode == G64FgMode::Off) != (mode == G64FgMode::Off);
        mode = out.mode;
        generated += out.mode == G64FgMode::Generate;
        held += out.mode == G64FgMode::Hold;
        off += out.mode == G64FgMode::Off;
        resets += out.reset;
        if (out.reset && out.mode != G64FgMode::Generate) check(false, "only a generated frame is a reset");
        if ((out.mode == G64FgMode::Generate) != (out.reason[0] == 0)) check(false, "every frame without generation has a reason, no other has");
        return out;
    }
    PolicyOutput play(double seconds, double fps) {
        PolicyOutput last{};
        for (uint32_t i = 0; i < static_cast<uint32_t>(seconds * fps + 0.5); i++) last = frame(fps);
        return last;
    }
    void clearCounts() { generated = held = off = resets = switches = 0; }
};

Game running() {
    Game game;
    game.play(5, 70);
    game.clearCounts();
    return game;
}

bool because(const PolicyOutput& out, const char* words) { return out.mode == G64FgMode::Off && std::strstr(out.reason, words); }

void testStart() {
    Game game;
    game.play(2.9, 70);
    check(game.generated == 0, "nothing is generated in the first 3 s");
    game.play(0.3, 70);
    check(game.generated > 0 && game.resets == 1, "then it starts, with one reset");

    game = Game();
    game.play(20, 58);
    check(game.generated == 0 && because(game.frame(58), "60 fps"), "58 fps do not start it");
    game = Game();
    game.play(20, 59.8);
    check(game.generated > 0, "a limiter at 60 that gives 59.8 does");

    game = Game();
    game.scene(false);
    game.play(10, 100);
    game.scene(true);
    for (int i = 0; i < 7; i++) game.frame(70);
    check(game.generated == 0, "seven frames with a scene after a menu do not start it");
    game.frame(70);
    check(game.generated == 1 && game.resets == 1, "the eighth does, as a reset");
}

void testOutside() {
    struct Row { const char* what; const char* reason; void (*apply)(PolicyInput&); };
    const Row rows[] = {
        { "option off", "switched off", [](PolicyInput& in) { in.optionOn = false; } },
        { "the system's chain", "restart", [](PolicyInput& in) { in.chainReady = false; } },
        { "no generator", "prepared", [](PolicyInput& in) { in.generatorReady = false; } },
        { "99 Hz", "100 pictures", [](PolicyInput& in) { in.refreshHz = 99; } },
        { "unknown refresh rate", "unknown", [](PolicyInput& in) { in.refreshHz = 0; } },
        { "window behind another", "in front", [](PolicyInput& in) { in.windowInFront = false; } },
    };
    for (const Row& row : rows) {
        Game game = running();
        row.apply(game.in);
        const PolicyOutput out = game.frame(70);
        char line[128];
        std::snprintf(line, sizeof line, "%s: off at once, no limit", row.what);
        check(because(out, row.reason) && game.policy.capNanoseconds() == 0, line);
    }
}

void testUnusableScenes() {
    struct Row { const char* what; void (*apply)(PolicyInput&); };
    const Row rows[] = {
        { "no scene", [](PolicyInput& in) { in.sceneFinished = in.viewValid = in.motionReady = false; } },
        { "no view", [](PolicyInput& in) { in.viewValid = false; } },
        { "no motion", [](PolicyInput& in) { in.motionReady = false; } },
        { "interface before the scene", [](PolicyInput& in) { in.interfaceBeforeScene = true; } },
        { "a covered screen", [](PolicyInput& in) { in.screenCoveredAfterScene = true; } },
    };
    for (const Row& row : rows) {
        Game game = running();
        const PolicyInput usable = game.in;
        row.apply(game.in);
        char line[128];
        const bool held = game.frame(70).mode == G64FgMode::Hold;
        game.in = usable;
        const PolicyOutput after = game.frame(70), next = game.frame(70);
        std::snprintf(line, sizeof line, "%s for one frame: held, then generated with one reset", row.what);
        check(held && after.mode == G64FgMode::Generate && after.reset && next.mode == G64FgMode::Generate && !next.reset, line);

        game = running();
        row.apply(game.in);
        for (int i = 0; i < 7; i++) game.frame(70);
        const bool heldSeven = game.held == 7;
        const PolicyOutput eighth = game.frame(70);
        std::snprintf(line, sizeof line, "%s for good: held seven frames, off with the eighth", row.what);
        check(heldSeven && eighth.mode == G64FgMode::Off, line);
    }

    for (const int period : { 2, 3, 4 }) {
        Game game = running();
        for (int i = 0; i < 2000; i++) {
            game.in.screenCoveredAfterScene = i % period == 0;
            game.frame(70);
        }
        char line[128];
        std::snprintf(line, sizeof line, "an effect in every %d. frame: switched off once and not again on", period);
        check(game.switches == 1 && game.mode == G64FgMode::Off, line);
    }
    Game game = running();
    for (int i = 0; i < 2000; i++) {
        game.in.screenCoveredAfterScene = i % 10 == 0;
        game.frame(70);
    }
    check(game.switches == 0 && game.generated == 1800 && game.resets == 200, "in every tenth: never switched off, one reset each");
}

void testRate() {
    Game game = running();
    game.play(20, 56);
    check(game.switches == 0 && game.mode == G64FgMode::Generate, "56 fps go on");
    game.play(1.9, 50);
    check(game.switches == 0, "50 fps for 1.9 s go on");
    game.play(1.5, 50);
    check(because(game.frame(50), "60 fps") && game.switches == 1, "50 fps for longer stop it");
    game.play(30, 57);
    check(game.switches == 1, "57 fps do not start it again");

    game = running();
    for (int i = 0; i < 600; i++) game.frame(i % 2 ? 48 : 68);
    check(game.switches == 0, "frames of alternating length with a mean above 55 fps go on");

    game = running();
    for (int i = 0; i < 20; i++) { game.frameOf(90); game.play(1.5, 70); }
    check(game.switches == 0 && game.resets == 0, "a hitch of 90 ms now and then changes nothing");
    const PolicyOutput pause = game.frameOf(3000);
    check(pause.mode == G64FgMode::Generate && pause.reset, "a pause of 3 s is a reset");
    game.play(5, 70);
    check(game.switches == 0 && game.resets == 1, "and nothing more");

    // generating itself takes the game from 63 to 50 fps
    game = Game();
    for (int i = 0; i < 10 * 60 * 55; i++) game.frame(game.mode == G64FgMode::Off ? 63 : 50);
    std::printf("       a game that generating makes too slow: %u starts in about 10 minutes\n", (game.switches + 1) / 2);
    check(game.switches <= 30, "a game that generating makes too slow is not switched on and off all the time");
}

void testPace() {
    Game game = running();
    const double ms = game.policy.capNanoseconds() / 1e6;
    std::printf("       144 Hz: at most %.1f fps\n", 1000 / ms);
    check(std::abs(ms - 2000.0 / 144 * 1.025) < 0.001, "the limit is 2 / refresh plus 2.5 %");
    game.in.vsync = true;
    game.frame(70);
    check(game.policy.capNanoseconds() == 0 && game.mode == G64FgMode::Generate, "no limit with VSync");

    game = running();
    game.scene(false);
    game.frame(70);
    const bool heldFree = game.mode == G64FgMode::Hold && game.policy.capNanoseconds() == 0;
    game.scene(true);
    game.frame(70);
    check(heldFree && game.policy.capNanoseconds() != 0, "no limit from the first frame without a scene (a loading screen), and again with one");

    // our own limit must not count as a slow game on any monitor
    for (const uint32_t hz : { 100u, 110u, 120u, 165u, 240u, 360u }) {
        Game paced;
        paced.in.refreshHz = hz;
        for (int i = 0; i < 60 * 60; i++) {
            const double limitMs = paced.policy.capNanoseconds() / 1e6;
            paced.frameOf(std::max(1000.0 / 90, limitMs));
        }
        char line[128];
        std::snprintf(line, sizeof line, "%u Hz, a game of 90 fps: started once and kept on", hz);
        check(paced.switches == 1 && paced.mode == G64FgMode::Generate && paced.resets == 1, line);
    }
}

void testViews() {
    Game game = running();
    game.in.eye[0] += 5000;
    const PolicyOutput teleport = game.frame(70), after = game.frame(70);
    check(teleport.reset && !after.reset, "a teleport is one reset");

    game.in.eye[1] += 150;
    check(!game.frame(70).reset, "a step of 150 units is none");

    game = running();
    bool reset = false;
    double speed = 0;                               // units a second
    for (int i = 0; i < 400; i++) {
        speed = std::min(speed + 150.0, 20000.0);
        const double ms = i % 50 == 49 ? 40 : 1000.0 / 70;
        game.in.eye[0] += static_cast<float>(speed * ms / 1000);
        reset |= game.frameOf(ms).reset;
    }
    check(!reset, "a vehicle that speeds up to 20,000 units a second is no cut, hitches included");

    game = running();
    for (int i = 0; i < 100; i++) {
        game.in.eye[0] += 300;                      // at once at 21,000 units a second
        game.frame(70);
    }
    check(game.resets == 1, "one that appears at such a speed is one reset, not one per frame");

    game = running();
    for (int i = 1; i <= 36; i++) { game.look(i * 40.0); game.frame(70); }
    check(game.resets == 0, "turning by 40 degrees a frame goes on");
    game.look(36 * 40.0 + 50);
    check(game.frame(70).reset, "50 degrees in one frame are a cut");

    game = running();
    game.in.verticalFov = 0.8f;
    const bool slight = game.frame(70).reset;
    game.in.verticalFov = 0.3f;
    const bool zoomedIn = game.frame(70).reset;
    game.in.verticalFov = 1.0f;
    check(!slight && zoomedIn && game.frame(70).reset, "a change of the field of view by more than 30 % is a cut, in and out");
}

void testFailure() {
    Game game = running();
    game.policy.fail("the runtime refused a frame");
    check(because(game.frame(70), "refused"), "a failure switches off and says why");
    game.policy.restart();
    game.play(10, 70);
    check(game.generated == 0, "a new generator does not bring it back");
    game.in.optionOn = false;
    game.frame(70);
    game.in.optionOn = true;
    game.play(1, 70);
    check(game.generated > 0, "the option switched off and on does");

    game = running();
    game.policy.restart();
    check(game.policy.capNanoseconds() == 0, "no limit after a restart");
    game.play(1, 70);
    check(game.generated > 0 && game.resets == 1, "after a restart it goes on with a reset");
}

}  // namespace

int main() {
    testStart();
    testOutside();
    testUnusableScenes();
    testRate();
    testPace();
    testViews();
    testFailure();
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
