// Offline test of the frame buffers and the render queue (no GPU, no game files): command order, data stability,
// the two-frame lead, lifetimes of retained objects, synchronous calls, shutdown with frames in flight, and a
// randomised run that must give the same result inline and threaded.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "batch_memory.h"
#include "frame_buffer.h"
#include "queued_dynamic_buffers.h"
#include "image_packer.h"
#include "lightmap_layout.h"
#include "render_queue.h"
#include "synchronised_runtime.h"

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

    // The same recording again and again: from the second on it uses the memory it has, and still runs in order.
    std::vector<void*> places[8];
    bool ordered = true;
    for (std::vector<void*>& round : places) {
        Executor again;
        for (int i = 0; i < kCount; ++i) {
            auto* command = buffer.append<AddCommand>(&runAdd);
            command->value = static_cast<uint64_t>(i);
            if (i % 1000 == 0) round.push_back(command);
        }
        for (size_t size : {600000u, 600000u, 3u * 1024 * 1024, 600000u, 100u, 2u * 1024 * 1024, 600000u}) {
            round.push_back(buffer.allocateData(size));
            std::memset(round.back(), 0xEE, size);
        }
        buffer.execute(&again);
        ordered = ordered && again.checksum == expected;
        buffer.recycle();
        std::sort(round.begin(), round.end());
    }
    check(ordered, "a buffer used again runs its commands in order");
    // small blocks may have taken a kept page for a big one, whose places then alternate
    check(places[5] == places[7], "a buffer used again allocates nothing for the same recording");
}

// What a buffer kept can be released in parts: every object once, in order, and the buffer is used again only after the last.
void testReleaseInParts() {
    static std::vector<int> order;
    order.clear();
    constexpr int kObjects = 1000;
    std::vector<int> objects(kObjects);
    FrameBuffer buffer;
    for (int i = 0; i < kObjects; ++i) {
        objects[i] = i;
        buffer.retain(&objects[i], [](void* object) { order.push_back(*static_cast<int*>(object)); });
    }
    const auto past = std::chrono::steady_clock::now();
    int calls = 1;
    while (!buffer.recycleUntil(past)) {
        check(!buffer.empty(), "a buffer with objects left is not empty");
        ++calls;
    }
    bool inOrder = order.size() == static_cast<size_t>(kObjects);
    for (int i = 0; inOrder && i < kObjects; ++i) inOrder = order[i] == i;
    check(inOrder && calls > 10 && buffer.empty(), "releasing in parts releases every object once and in order");
}

// The frames after a load: one keeps far more than others. No frame pays for all of it, the rest follows, and a wait releases everything.
void testReleaseTimeLimit() {
    static std::atomic<int> released;
    const auto slowRelease = [](void*) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(20);
        while (std::chrono::steady_clock::now() < end) {}
        released.fetch_add(1);
    };
    constexpr int kObjects = 2000;   // 40 ms of releasing
    for (int threaded = 0; threaded < 2; ++threaded) {
        released = 0;
        Executor executor;
        RenderQueue queue({&executor, 2, threaded != 0});
        record(queue, 1);
        for (int i = 0; i < kObjects; ++i) queue.recording().retain(&executor, slowRelease);
        int mostInOneFrame = 0;
        int frames = 0;
        for (; released < kObjects && frames < 200; ++frames) {
            const int before = released;
            record(queue, 2);
            queue.endFrame();
            mostInOneFrame = (std::max)(mostInOneFrame, released - before);
            if (threaded) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(released == kObjects && frames > 5, "what a full frame kept is released over several frames");
        check(mostInOneFrame < kObjects / 4, "no frame releases more than its time allows");

        for (int i = 0; i < kObjects; ++i) queue.recording().retain(&executor, slowRelease);
        queue.endFrame();
        queue.drain();
        check(released == 2 * kObjects, "a wait for the render thread releases everything");
    }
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

// What a buffer marked holdForFrame keeps is there until the frame has run, however often the game thread waits within it.
void testHeldForFrame() {
    Executor executor;
    RenderQueue queue({&executor, 2, true});
    Tracked held, plain;
    void* data = queue.recording().allocateData(sizeof(uint64_t));
    *static_cast<uint64_t*>(data) = 7;
    use(queue.recording(), held);
    queue.recording().holdForFrame();
    queue.drain();
    use(queue.recording(), plain);
    queue.drain();
    check(held.releases == 0 && plain.releases == 1, "a wait within the frame releases what is not held for it");
    for (int i = 0; i < 4; ++i) *static_cast<uint64_t*>(queue.recording().allocateData(sizeof(uint64_t))) = 9, record(queue, 1), queue.drain();
    check(*static_cast<uint64_t*>(data) == 7, "the data of a held buffer is not given to another");
    executor.hold = true;
    record(queue, 1);
    queue.endFrame();
    check(held.releases == 0, "closing the frame does not release it before its last buffer has run");
    executor.hold = false;
    queue.drain();
    check(held.releases == 1, "it is released once the frame has run");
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

// What the hook before a publication posts (the wait for the texture copies a frame's small updates were left with) runs on the
// executor before the commands recorded so far, and before a synchronous call.
struct PublishHook {
    RenderQueue* queue = nullptr;
    int calls = 0;                 // game thread
    std::mutex mutex;
    std::vector<uint64_t> seen;    // the commands that had run when each posted call ran
};

void runHookPosted(void* executor, void* argument) {
    auto* posted = static_cast<PublishHook*>(argument);
    std::lock_guard<std::mutex> lock(posted->mutex);
    posted->seen.push_back(static_cast<Executor*>(executor)->commands.load());
}

void testBeforePublish() {
    for (const bool threaded : {false, true}) {
        PublishHook hook;
        Executor executor;
        RenderQueue queue({&executor, 2, threaded});
        hook.queue = &queue;
        queue.setBeforePublish([](void* context) {
            auto* called = static_cast<PublishHook*>(context);
            ++called->calls;
            called->queue->post(&runHookPosted, called);
        }, &hook);
        record(queue, 1);
        record(queue, 2);
        queue.endFrame();                          // one call: nothing has run
        record(queue, 3);
        queue.drain();                             // one for the drain, one for its buffer: two commands have run
        queue.drain();                             // nothing recorded: the drain's call alone
        record(queue, 4);
        SyncArgument argument;
        queue.runSync(&runSyncRead, &argument);    // one for the call, one for its buffer: three commands have run
        queue.setBeforePublish(nullptr, nullptr);
        record(queue, 5);
        queue.drain();
        std::lock_guard<std::mutex> lock(hook.mutex);
        check(hook.calls == 6, "the hook runs before every publication, and at the start of a drain and of a synchronous call");
        check(hook.seen == std::vector<uint64_t>{0, 2, 2, 3, 3, 3}, "what the hook posts runs before the commands recorded before the publication");
        check(executor.commands == 5, "the commands all ran");
    }
}

struct IdleRuntime final : MaterialShaderRuntime {
    void initialiseMaterial(Material&) override {}
    void drawMesh(Material&, int) override {}
};

// Replacing shader states does not wait for the frames that draw with them, up to a number per frame that bounds what they hold.
void testReplacedStates() {
    constexpr int kMost = SynchronisedRuntime::kMaxReplacedPerFrame;
    Executor executor;
    RenderQueue queue({&executor, 2, true});
    IdleRuntime idle;
    SynchronisedRuntime runtime(idle, queue);
    Tracked first, second;
    executor.hold = true;   // whoever waits now waits for good
    record(queue, 1);
    use(queue.recording(), first);
    for (int i = 0; i < kMost - 1; ++i) runtime.stateReplaced();
    queue.endFrame();
    record(queue, 2);
    use(queue.recording(), second);
    for (int i = 0; i < kMost - 1; ++i) runtime.stateReplaced();
    check(queue.stats().gameWaits == 0 && executor.commands == 0, "replacing states does not wait, and each frame counts its own");
    check(first.releases == 0 && second.releases == 0, "what the frames hold stays until they have run");
    executor.hold = false;
    runtime.stateReplaced();
    check(executor.commands == 2 && first.releases == 1 && second.releases == 1, "the last one a frame may replace has the queue drawn");
    record(queue, 3);
    runtime.stateReplaced();
    runtime.finishDraws();
    check(executor.commands == 3, "finishDraws has everything recorded drawn");
    // On the render thread, where waiting for the queue would never end.
    queue.runSync([](void*, void* argument) {
        auto* self = static_cast<SynchronisedRuntime*>(argument);
        self->finishDraws();
        for (int i = 0; i < kMost + 1; ++i) self->stateReplaced();
    }, &runtime);

    Executor inlineExecutor;
    RenderQueue inlineQueue({&inlineExecutor, 2, false});
    SynchronisedRuntime inlineRuntime(idle, inlineQueue);
    record(inlineQueue, 1);
    inlineRuntime.stateReplaced();
    check(inlineExecutor.commands == 0, "without a render thread a replaced state leaves the frame open too");
    inlineRuntime.finishDraws();
    check(inlineExecutor.commands == 1, "and finishDraws runs what it has so far");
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

struct RecordingObserver final : LightmapObserver {
    struct Range {
        const void* material;
        int first, last;
    };
    std::vector<Range> ranges;
    std::vector<const void*> white;
    int warnings = 0;
    void pageRange(const void* material, int first, int last) override { ranges.push_back({material, first, last}); }
    void usesWhiteLightmap(const void* material) override { white.push_back(material); }
    void warn(const char*, int, int) override { ++warnings; }
};

void testLightmapPacker() {
    ImagePacker packer(512, 256, 7);
    std::vector<uint8_t> grid(512 * 256, 0);
    std::mt19937 random(99);
    int placed = 0;
    bool overlap = false, outside = false, reachedLastRows = false;
    for (int i = 0; i < 4000; ++i) {
        const int w = 4 + static_cast<int>(random() % 60), h = 4 + static_cast<int>(random() % 30);
        int x = 0, y = 0;
        if (!packer.addBlock(w, h, x, y)) continue;
        ++placed;
        if (x < 0 || y < 0 || x + w > 512 || y + h > 256) outside = true;
        if (y + h > 254) reachedLastRows = true;
        for (int row = y; row < y + h && row < 256; ++row)
            for (int column = x; column < x + w && column < 512; ++column) overlap = overlap || grid[static_cast<size_t>(row) * 512 + column]++;
    }
    check(placed > 40, "the packer places many blocks on a page");
    check(!overlap && !outside, "no two blocks overlap and all lie on the page");
    check(!reachedLastRows, "the last two rows of a page stay free");
    int x = 0, y = 0;
    check(!packer.addBlock(513, 4, x, y) && !packer.addBlock(4, 300, x, y), "a block larger than the page is refused");
    ImagePacker empty(512, 256, 0);
    check(empty.addBlock(512, 100, x, y) && x == 0 && y == 0, "the first block goes to the top left");
    check(empty.addBlock(100, 100, x, y) && y == 100, "a second block of the full width goes below");
}

void testLightmapLayout() {
    RecordingObserver observer;
    LightmapLayout layout(observer, 4096, 4096, 16384);
    int materials[3];
    layout.begin();
    int offset[2] = {};
    const int first = layout.allocate(32, 32, offset, &materials[0]);
    const int again = layout.allocate(32, 32, offset, &materials[0]);
    const int second = layout.allocate(32, 32, offset, &materials[1]);
    check(first == again && second == first + 1, "a block of the same material keeps the sort id; a new material starts a new one");
    check(!observer.ranges.empty() && observer.ranges[0].material == &materials[0] && observer.ranges[0].first == 0 && observer.ranges[0].last == 0,
          "a material's page range starts at the page it began on");

    int pagesBefore = 0;
    for (int i = 0; i < 200; ++i) layout.allocate(120, 60, offset, &materials[1]);
    check(observer.ranges.back().material == &materials[1] && observer.ranges.back().last >= 1, "blocks that fill a page continue on a new one and widen the range");
    pagesBefore = observer.ranges.back().last;
    check(layout.allocateWhite(&materials[2]) == layout.allocateWhite(&materials[2]) && observer.white.size() == 2, "the white lightmap has one sort id per material");
    layout.allocate(8, 8, offset, &materials[0]);   // the sort ids stay in step
    layout.end();
    check(layout.pageCount() == pagesBefore + 1, "the page count is the last page plus one");
    check(layout.sortIdCount() > 3 && layout.sortInfo().size() >= 3, "sort ids and their infos");
    int w = 0, h = 0;
    layout.pageSize(0, w, h);
    check(w == 512 && h == 256, "a map page is 512 by 256 at the start scale");
    layout.pageSize(-1, w, h);
    check(w == 1 && h == 1, "the white pages are 1 by 1");
    layout.pageSize(layout.pageCount() - 1, w, h);
    check(w == 512 && h <= 256 && (h & (h - 1)) == 0, "the last page is trimmed to a power of two");

    const int size[2] = {16, 16};
    int dynamicOffset[2];
    const int page = layout.allocateDynamic(size, dynamicOffset, 1);
    int next[2];
    layout.allocateDynamic(size, next, 1);
    check(page == layout.dynamicPage() && (next[0] != dynamicOffset[0] || next[1] != dynamicOffset[1]), "dynamic blocks of one frame do not overlap");
    layout.allocateDynamic(size, next, 2);
    check(next[0] == 0 && next[1] == 0, "a new frame starts the dynamic page again");

    LightmapLayout bigger(observer, 4096, 4096, 16384);
    bigger.setScale(2);
    bigger.begin();
    bigger.allocate(8, 8, offset, &materials[0]);
    bigger.end();
    bigger.pageSize(0, w, h);
    check(w == 1024 && h <= 512, "scale 2 gives pages twice the width (1024)");
    LightmapLayout limited(observer, 256, 256, 16384);
    limited.begin();
    limited.allocate(8, 8, offset, &materials[0]);
    limited.end();
    limited.pageSize(0, w, h);
    check(w == 256 && h <= 256, "the hardware's largest texture limits the page");
}

}   // namespace


// ---- dynamic buffer fronts: the game writes while the render thread is still drawing the previous frame

// A shader API dynamic buffer: it places each lock at its own cursor, which starts away from the front's so the bind translation matters.
struct FakeVertexTwin final : IVertexBuffer {
    static constexpr int kCapacity = 256;
    static constexpr int kStride = 12;   // VERTEX_POSITION
    std::vector<uint8_t> memory = std::vector<uint8_t>(kCapacity * kStride);
    int cursor = 5;
    int locks = 0;
    int VertexCount() const override { return cursor; }
    VertexFormat_t GetVertexFormat() const override { return VERTEX_POSITION; }
    bool IsDynamic() const override { return true; }
    void BeginCastBuffer(VertexFormat_t) override {}
    void EndCastBuffer() override {}
    int GetRoomRemaining() const override { return kCapacity - cursor; }
    bool Lock(int count, bool, VertexDesc_t& desc) override {
        if (cursor + count > kCapacity) cursor = 0;
        ++locks;
        desc = VertexDesc_t();
        desc.m_pPosition = reinterpret_cast<float*>(memory.data() + static_cast<size_t>(cursor) * kStride);
        desc.m_nFirstVertex = cursor;
        cursor += count;
        return true;
    }
    void Unlock(int, VertexDesc_t&) override {}
    void Spew(int, const VertexDesc_t&) override {}
    void ValidateData(int, const VertexDesc_t&) override {}
};

struct BindProbe {
    DynamicVertexFront* front;
    FakeVertexTwin* twin;
    int offsetInBytes, firstVertex;
    int expectedFirst;
    uint8_t expectedByte;
    std::atomic<int>* wrong;
};

void runBindProbe(void* executor, const void* payload) {
    const auto* probe = static_cast<const BindProbe*>(payload);
    auto* self = static_cast<Executor*>(executor);
    if (const int delay = self->delayMicroseconds.load(std::memory_order_relaxed)) spin(std::chrono::microseconds(delay));
    const DynamicVertexFront::Bind bind = probe->front->translate(executor, probe->offsetInBytes, probe->firstVertex);
    // The bind must point at where the twin holds this frame's data, and the data there must be what the game wrote.
    const bool placed = bind.buffer == probe->twin && bind.firstVertex == probe->twin->cursor - 4 &&
                        bind.offsetInBytes == bind.firstVertex * FakeVertexTwin::kStride &&
                        probe->twin->memory[static_cast<size_t>(bind.firstVertex) * FakeVertexTwin::kStride] == probe->expectedByte;
    if (!placed) probe->wrong->fetch_add(1);
}

void testDynamicBuffers() {
    for (const bool threaded : {false, true}) {
        Executor executor;
        executor.delayMicroseconds = 300;
        RenderQueue queue({&executor, 2, threaded});
        FakeVertexTwin twin;
        DynamicVertexFront front(queue, VERTEX_POSITION, twin.GetRoomRemaining(), [&](void*) -> IVertexBuffer* { return &twin; });
        std::atomic<int> wrong{0};
        check(front.GetRoomRemaining() == FakeVertexTwin::kCapacity - 5, "the front mirrors the twin's room");
        for (int frame = 0; frame < 40; ++frame) {
            VertexDesc_t desc;
            check(front.Lock(4, true, desc), "a front lock succeeds");
            const int first = desc.m_nFirstVertex;
            auto* bytes = reinterpret_cast<uint8_t*>(desc.m_pPosition);
            std::memset(bytes, 0x10 + frame, 4 * FakeVertexTwin::kStride);
            front.Unlock(4, desc);
            // The game reuses its memory at once (the next frame's lock); the render thread must still see this frame's data.
            std::memset(bytes, 0xEE, 4 * FakeVertexTwin::kStride);
            *queue.recording().append<BindProbe>(&runBindProbe) = {&front, &twin, first * FakeVertexTwin::kStride, first, 0, static_cast<uint8_t>(0x10 + frame), &wrong};
            queue.endFrame();
        }
        queue.drain();
        check(wrong.load() == 0, threaded ? "dynamic buffer data and binds are right with the render thread behind" : "dynamic buffer data and binds are right inline");
        check(twin.locks == 40, "every unlock reached the twin once");
        queue.shutdown();
    }
}

// A draw's view of batch memory: the bytes that were written when it was recorded.
struct BatchRead {
    const std::byte* bytes;
    size_t count;
    std::byte value;
    std::atomic<int>* wrong;
};
void runBatchRead(void*, const void* payload) {
    const auto* read = static_cast<const BatchRead*>(payload);
    for (size_t i = 0; i < read->count; ++i)
        if (read->bytes[i] != read->value) {
            read->wrong->fetch_add(1);
            return;
        }
}

// Batches of random sizes, grown by appending, drawn whole or in ranges, changed after a draw and drawn again in a later buffer:
// what a recorded draw points to must still hold its bytes when the render thread, frames behind, reads it.
void testBatchMemory() {
    for (const bool threaded : {false, true}) {
        Executor executor;
        std::atomic<int> wrong{0};
        RenderQueue queue({&executor, 2, threaded});
        BatchPagePool pool;
        {
            BatchMemory batch(pool);
            std::mt19937 random(7);
            const auto draw = [&](size_t from, size_t count, std::byte value) {
                auto* read = queue.recording().append<BatchRead>(&runBatchRead);
                batch.keepFor(queue.recording(), queue.bufferSerial());
                *read = {batch.data() + from, count, value, &wrong};
            };
            uint32_t value = 0;
            for (int frame = 0; frame < 120; ++frame) {
                for (int step = 0; step < 12; ++step) {
                    batch.startNext();
                    size_t size = 0;
                    std::byte written{};
                    for (uint32_t append = random() % 4 + 1; append > 0; --append) {
                        const size_t reserved = random() % 400000 + 1, used = random() % reserved + 1;
                        written = static_cast<std::byte>(++value);
                        std::byte* memory = batch.reserve(size + reserved);
                        std::memset(memory + size, static_cast<int>(written), used);
                        batch.written(size + used);
                        draw(size, used, written);
                        size += used;
                        if (random() % 16 == 0) queue.drain();   // a synchronous call between two appends
                    }
                    if (random() % 3 == 0) {
                        batch.detach();
                        written = static_cast<std::byte>(++value);
                        std::memset(batch.data(), static_cast<int>(written), size);
                        draw(0, size, written);
                    }
                }
                queue.endFrame();
            }
            queue.drain();
        }
        check(wrong.load() == 0, threaded ? "recorded draws read what was written, with the render thread behind" : "recorded draws read what was written, inline");
        const size_t large = 3 * BatchPagePool::kPageBytes;
        BatchMemory big(pool);
        check(big.reserve(large) != nullptr && big.room() >= large, "a batch larger than a page gets one of its own");
        check(pool.pageCount() <= BatchPagePool::kUnusedPagesKept + 1, "pages no buffer uses any more are freed beyond the kept ones");
        queue.shutdown();
    }
}

int main() {
    testFrameBuffer();
    testReleaseInParts();
    testReleaseTimeLimit();
    testInlineMatchesThreaded();
    testTwoFrameLead();
    testNoWaitWhenRenderKeepsUp();
    testLifetimes();
    testHeldForFrame();
    testSync();
    testBeforePublish();
    testReplacedStates();
    testShutdownWithFramesInFlight();
    testStress();
    testDynamicBuffers();
    testBatchMemory();
    testLightmapPacker();
    testLightmapLayout();
    std::printf("queuetest: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
