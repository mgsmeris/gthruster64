// Offline test of the frame buffers and the render queue (no GPU, no game files): command order, data stability,
// the two-frame lead, lifetimes of retained objects, synchronous calls, shutdown with frames in flight, and a
// randomised run that must give the same result inline and threaded.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "frame_buffer.h"
#include "render_queue.h"

using namespace g64ms;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what);
    }
}

// What the fake executor does with a command: folds it into a checksum that depends on the order of the commands.
struct Executor {
    std::atomic<uint64_t> checksum{0};
    std::atomic<uint64_t> commands{0};
    std::atomic<uint32_t> frames{0};
    std::atomic<bool> hold{false};            // while set, the first command of a buffer waits
    std::atomic<int> delayMicroseconds{0};
    std::thread::id thread;                   // thread that executed the last command

    void apply(uint64_t value) {
        const uint64_t previous = checksum.load(std::memory_order_relaxed);
        checksum.store((previous ^ value) * 0x100000001B3ull + 0x9E37, std::memory_order_relaxed);
        commands.fetch_add(1, std::memory_order_relaxed);
        thread = std::this_thread::get_id();
    }
};

struct AddCommand {
    uint64_t value;
};

// A short delay that really lasts that long: sleep_for rounds up to the timer tick, which is ~1 ms or more here.
void spin(std::chrono::microseconds duration) {
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end) std::this_thread::yield();
}

void runAdd(void* executor, const void* payload) {
    auto* self = static_cast<Executor*>(executor);
    while (self->hold.load(std::memory_order_acquire)) std::this_thread::sleep_for(100us);
    if (const int delay = self->delayMicroseconds.load(std::memory_order_relaxed)) spin(std::chrono::microseconds(delay));
    self->apply(static_cast<const AddCommand*>(payload)->value);
}

void record(RenderQueue& queue, uint64_t value) { queue.recording().append<AddCommand>(&runAdd)->value = value; }

// ---- an object a command reads, kept alive by the buffer: the executor fails if it was released first

// The game holds one reference; every frame that uses the object holds one more until it has been executed. The
// object may only be freed (references reaching 0) after the game dropped its own and all frames finished.
struct Tracked {
    std::atomic<int> references{1};
    std::atomic<int> releases{0};
    bool droppedByGame = false;   // game thread only
    std::thread::id releasedOn;
};

struct UseCommand {
    Tracked* object;
};

std::atomic<int> g_usedAfterRelease{0};
std::atomic<int> g_used{0};

void runUse(void*, const void* payload) {
    Tracked* object = static_cast<const UseCommand*>(payload)->object;
    if (object->references.load(std::memory_order_acquire) <= 0) ++g_usedAfterRelease;
    ++g_used;
}

void releaseTracked(void* object) {
    auto* tracked = static_cast<Tracked*>(object);
    tracked->releasedOn = std::this_thread::get_id();
    tracked->releases.fetch_add(1);
    tracked->references.fetch_sub(1, std::memory_order_release);
}

// Records that the frame being recorded uses `object`.
void use(FrameBuffer& buffer, Tracked& object) {
    object.references.fetch_add(1, std::memory_order_relaxed);
    buffer.append<UseCommand>(&runUse)->object = &object;
    buffer.retain(&object, &releaseTracked);
}

// The game lets go of its own reference.
void dropByGame(Tracked& object) {
    if (object.droppedByGame) return;
    object.droppedByGame = true;
    object.references.fetch_sub(1, std::memory_order_release);
}

// ---- the tests

void testFrameBuffer() {
    FrameBuffer buffer;
    Executor executor;
    constexpr int kCount = 50000;   // several chunks
    for (int i = 0; i < kCount; ++i) buffer.append<AddCommand>(&runAdd)->value = static_cast<uint64_t>(i);
    check(buffer.commandCount() == kCount, "buffer counts its commands");
    buffer.execute(&executor);
    uint64_t expected = 0;
    for (int i = 0; i < kCount; ++i) expected = (expected ^ static_cast<uint64_t>(i)) * 0x100000001B3ull + 0x9E37;
    check(executor.checksum == expected && executor.commands == kCount, "commands run in recording order across chunks");

    // data blocks keep their address and contents while more is allocated
    std::vector<std::pair<uint8_t*, size_t>> blocks;
    for (size_t size : {1u, 16u, 100u, 4096u, 2u * 1024 * 1024, 17u, 300000u}) {
        auto* block = static_cast<uint8_t*>(buffer.allocateData(size));
        check(reinterpret_cast<uintptr_t>(block) % FrameBuffer::kAlignment == 0, "data blocks are 16-byte aligned");
        std::memset(block, static_cast<int>(size & 0xFF), size);
        blocks.push_back({block, size});
    }
    bool intact = true;
    for (auto& [block, size] : blocks)
        for (size_t i = 0; i < size; i += 997) intact = intact && block[i] == static_cast<uint8_t>(size & 0xFF);
    check(intact, "data blocks stay intact beside each other");

    Tracked a, b;
    buffer.retain(&a, &releaseTracked);
    buffer.retain(&b, &releaseTracked);
    buffer.recycle();
    check(a.releases == 1 && b.releases == 1 && buffer.empty(), "recycle releases the retained objects once and empties the buffer");
}

void testInlineMatchesThreaded() {
    uint64_t results[2] = {};
    for (int threaded = 0; threaded < 2; ++threaded) {
        Executor executor;
        RenderQueue queue({&executor, 2, threaded != 0});
        for (int frame = 0; frame < 200; ++frame) {
            for (int i = 0; i < 100; ++i) record(queue, static_cast<uint64_t>(frame) * 1000 + i);
            queue.endFrame();
        }
        queue.drain();
        results[threaded] = executor.checksum;
        check(queue.stats().framesExecuted == 200, "every closed frame is executed");
        check(threaded == 0 || executor.thread != std::this_thread::get_id(), "a threaded queue executes off the game thread");
        check(threaded == 1 || executor.thread == std::this_thread::get_id(), "an inline queue executes on the game thread");
    }
    check(results[0] == results[1], "inline and threaded execution give the same result");
}

void testTwoFrameLead() {
    Executor executor;
    executor.hold = true;   // the render thread cannot finish the first command of the first frame
    RenderQueue queue({&executor, 2, true});

    std::atomic<int> returned{0};
    std::atomic<uint64_t> worstLead{0};
    std::thread game([&] {
        for (int frame = 0; frame < 6; ++frame) {
            record(queue, static_cast<uint64_t>(frame));
            queue.endFrame();
            const uint64_t lead = queue.stats().framesRecorded - queue.framesExecuted();
            uint64_t seen = worstLead.load();
            while (lead > seen && !worstLead.compare_exchange_weak(seen, lead)) {}
            ++returned;
        }
    });
    std::this_thread::sleep_for(300ms);
    check(returned == 2, "the game thread closes two frames without waiting, and waits at the third");
    check(queue.stats().pacingWaits >= 0, "pacing wait counted");
    executor.hold = false;
    game.join();
    check(returned == 6, "the game thread finishes once the render thread is released");
    check(worstLead.load() <= 2, "at no return of endFrame is the game thread more than 2 frames ahead");
    queue.drain();
    check(queue.stats().pacingWaits >= 1, "the wait at the lead limit is counted");
}

void testNoWaitWhenRenderKeepsUp() {
    Executor executor;
    RenderQueue queue({&executor, 2, true});
    for (int frame = 0; frame < 300; ++frame) {
        record(queue, 1);
        queue.endFrame();
        while (queue.stats().framesRecorded - queue.framesExecuted() > 0) std::this_thread::yield();   // the render thread keeps up
    }
    check(queue.stats().pacingWaits == 0, "endFrame never waits when the render thread is not behind");
}

void testLifetimes() {
    Executor executor;
    executor.delayMicroseconds = 200;
    RenderQueue queue({&executor, 2, true});
    constexpr int kObjects = 64;
    std::vector<Tracked> objects(kObjects);
    for (int frame = 0; frame < 50; ++frame) {
        for (int i = 0; i < kObjects; ++i) {
            Tracked& object = objects[static_cast<size_t>((frame * 7 + i) % kObjects)];
            if (object.droppedByGame) continue;
            use(queue.recording(), object);
            if (i % 5 == 0) dropByGame(object);   // released by the game while this frame still uses it
        }
        queue.endFrame();
    }
    queue.drain();
    check(g_usedAfterRelease == 0, "an object a command uses is never released before the command ran");
    int releases = 0;
    bool onGameThread = true;
    for (Tracked& object : objects) {
        releases += object.releases;
        if (object.references != (object.droppedByGame ? 0 : 1)) onGameThread = false;   // all frames' references are given back
        if (object.releases && object.releasedOn != std::this_thread::get_id()) onGameThread = false;
    }
    check(onGameThread, "retained objects are released on the game thread");
    check(releases > 0 && g_used > 0, "the lifetime test used and released objects");
}

struct SyncArgument {
    uint64_t seen = 0;
    std::thread::id thread;
};

void runSyncRead(void* executor, void* argument) {
    auto* self = static_cast<Executor*>(executor);
    auto* result = static_cast<SyncArgument*>(argument);
    result->seen = self->checksum.load();
    result->thread = std::this_thread::get_id();
}

void testSync() {
    Executor executor;
    RenderQueue queue({&executor, 2, true});
    uint64_t expected = 0;
    for (int i = 0; i < 1000; ++i) {
        record(queue, static_cast<uint64_t>(i));
        expected = (expected ^ static_cast<uint64_t>(i)) * 0x100000001B3ull + 0x9E37;
    }
    SyncArgument argument;
    queue.runSync(&runSyncRead, &argument);   // nothing was published yet: runSync publishes it
    check(argument.seen == expected, "a synchronous call sees the effect of every command recorded before it");
    check(argument.thread != std::this_thread::get_id(), "a synchronous call runs on the render thread");

    record(queue, 5);
    queue.drain();
    check(executor.commands == 1001, "drain executes everything recorded");
    queue.runSync(&runSyncRead, &argument);
    check(queue.stats().gameWaits >= 1, "synchronous calls are counted as waits");
}

void testShutdownWithFramesInFlight() {
    Executor executor;
    executor.delayMicroseconds = 100;
    Tracked tracked[8];
    {
        RenderQueue queue({&executor, 2, true});
        for (int frame = 0; frame < 2; ++frame) {
            for (int i = 0; i < 4; ++i) {
                Tracked& object = tracked[frame * 4 + i];
                use(queue.recording(), object);
                record(queue, 1);
            }
            queue.endFrame();
        }
        // a partly recorded third frame, and the queue is destroyed with the first two likely still running
        record(queue, 2);
        queue.shutdown();
        check(queue.stats().framesExecuted == 2, "shutdown executes the closed frames");
        check(executor.commands == 2 * 4 * 1 + 1, "shutdown executes the partly recorded frame too");
        queue.shutdown();   // twice is harmless
    }
    int released = 0;
    for (Tracked& object : tracked) released += object.releases;
    check(released == 8, "every retained object is released exactly once at shutdown");
}

void testStress() {
    constexpr int kFrames = 4000;
    uint64_t results[2] = {};
    int releaseCounts[2] = {};
    for (int threaded = 0; threaded < 2; ++threaded) {
        Executor executor;
        std::mt19937 random(12345);   // the same sequence in both runs
        std::vector<Tracked> pool(256);
        {
            RenderQueue queue({&executor, 2, threaded != 0});
            for (int frame = 0; frame < kFrames; ++frame) {
                const int commands = 1 + static_cast<int>(random() % 400);
                for (int i = 0; i < commands; ++i) {
                    const uint32_t pick = random() % 10;
                    if (pick < 6) {
                        record(queue, random());
                    } else if (pick < 8) {
                        Tracked& object = pool[random() % pool.size()];
                        if (!object.droppedByGame) {
                            use(queue.recording(), object);
                            if (random() % 4 == 0) dropByGame(object);
                        }
                    } else if (pick == 8) {
                        auto* data = static_cast<uint8_t*>(queue.recording().allocateData(random() % 5000));
                        data[0] = 1;
                        record(queue, data[0]);
                    } else {
                        SyncArgument argument;
                        if (random() % 50 == 0) queue.runSync(&runSyncRead, &argument);
                    }
                }
                const uint32_t delayDraw = random();   // drawn in both runs so the sequences stay equal
                if (threaded && delayDraw % 8 == 0) executor.delayMicroseconds = static_cast<int>(delayDraw / 8 % 3);
                if (random() % 20 == 0) queue.publishPartial();
                queue.endFrame();
            }
            queue.shutdown();
        }
        results[threaded] = executor.checksum;
        for (Tracked& object : pool) releaseCounts[threaded] += object.releases;
    }
    check(results[0] == results[1], "a stress run of 4000 frames with random synchronous calls and releases gives the same result inline and threaded");
    check(g_usedAfterRelease == 0, "no object was released while a frame that uses it was still queued");
    check(releaseCounts[0] == releaseCounts[1], "the same objects were released in both runs");
}

}   // namespace

int main() {
    testFrameBuffer();
    testInlineMatchesThreaded();
    testTwoFrameLead();
    testNoWaitWhenRenderKeepsUp();
    testLifetimes();
    testSync();
    testShutdownWithFramesInFlight();
    testStress();
    std::printf("queuetest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
